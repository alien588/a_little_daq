/*
 * openDAQ Device for a DAQ Jam board reached over USB serial.
 *
 * Replaces the earlier function block. A Device is the honest shape for this:
 * the Arduino *is* a device, so it belongs in openDAQ's Add Device path with a
 * connection string, publishing DeviceInfo and a Device -> Channel -> signals
 * structure, rather than being a transform you point at a port.
 *
 *     daqjam://COM6          Windows
 *     daqjam:///dev/ttyACM0  POSIX
 *     daqjam://tcp:127.0.0.1:9001   the fake_uno.py test seam
 *
 * The device owns the serial link, the worker thread and the stream dump; the
 * channel owns only its signals. There is one link serving the whole device, so
 * putting it here rather than in the channel keeps a single reader loop.
 *
 * Identity comes from two places and neither alone is sufficient. The USB
 * descriptor gives a serial, manufacturer and model without any cooperation
 * from the firmware, and on a genuine Uno R3 that serial is factory-unique. But
 * a CH340 clone reports no serial at all, so the device can also describe
 * itself over the wire with DAQJAM_DEVICE_INFO, which additionally carries the
 * firmware version the descriptor can never know.
 */

#pragma once

#include <daqjam_usb_module/byte_link.h>
#include <daqjam_usb_module/common.h>
#include <daqjam_usb_module/daqjam_usb_channel_impl.h>
#include <daqjam_usb_module/serial_enumerator.h>
#include <daqjam_usb_module/usb_wire.h>

#include <opendaq/device_impl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

/// Connection string scheme. "daqjam://COM6" and friends.
constexpr char DAQJAM_CONNECTION_PREFIX[] = "daqjam";

/**
 * Split "daqjam://COM6" into its transport part ("COM6").
 *
 * Also accepts "daqjam://tcp:host:port", which it rewrites to the
 * "tcp://host:port" form makeByteLink understands -- the alternative would be
 * a nested "daqjam://tcp://..." that no URI parser likes.
 *
 * Pure, so it is unit-testable without hardware.
 */
bool parseConnectionString(const std::string& connectionString, std::string& transport);

/// Build "daqjam://COM6" from a port name.
std::string makeConnectionString(const std::string& port);

/**
 * The inverse of parseConnectionString's rewrite: "tcp://host:port" becomes
 * "tcp:host:port", so it can be embedded in a daqjam:// connection string
 * without a second "://" that no URI parser accepts. A plain port name is
 * returned unchanged.
 *
 * parseConnectionString(makeConnectionString(toDaqJamTransport(t))) == t.
 */
std::string toDaqJamTransport(const std::string& transport);

class DaqJamUsbDeviceImpl final : public Device
{
public:
    explicit DaqJamUsbDeviceImpl(const ModuleInfoPtr& moduleInfo,
                                 const ContextPtr& ctx,
                                 const ComponentPtr& parent,
                                 const StringPtr& localId,
                                 const std::string& connectionString,
                                 const std::string& transport,
                                 const daqjam::SerialPortInfo& portInfo,
                                 const PropertyObjectPtr& config);
    ~DaqJamUsbDeviceImpl() override;

    static DeviceTypePtr CreateType(const ModuleInfoPtr& moduleInfo);

    /// DeviceInfo for discovery, built from the USB descriptor alone. The
    /// firmware has not been contacted at this point, so it cannot contribute.
    /// Returns the *mutable* config type: onGetInfo needs to overlay identity
    /// the firmware reported, and the read-only DeviceInfoPtr has no setters.
    static DeviceInfoConfigPtr CreateDiscoveredInfo(const ModuleInfoPtr& moduleInfo,
                                                    const daqjam::SerialPortInfo& portInfo);

    // IDevice
    DeviceInfoPtr onGetInfo() override;
    std::uint64_t onGetTicksSinceOrigin() override;

    /**
     * Release the serial port when the device is *removed*, not when it is
     * destroyed.
     *
     * openDAQ does not guarantee the destructor runs at removal: anything still
     * holding a reference -- a GUI's tree selection, a reader, a bound script
     * variable -- keeps the device alive, and with it an open exclusive serial
     * port. Reconnecting then failed with "Access is denied (5)" because the
     * previous instance still had the port.
     *
     * This is removedNoLock rather than removed because removed() runs under
     * the component lock, and the worker thread being joined here calls back
     * into the component (status, packets) -- joining under that lock invites a
     * deadlock.
     */
    void removedNoLock() override;

    bool allowAddDevicesFromModules() override
    {
        return false;
    }
    bool allowAddFunctionBlocksFromModules() override
    {
        return true;
    }

private:
    // --- setup ---
    void initProperties(const PropertyObjectPtr& config);
    void initIoFolderAndChannel();
    void readProperties();
    void propertyChanged();
    void rebuildDeviceInfo();

    /// Stop the worker, close the link and the dump file. Idempotent, so the
    /// destructor can call it as a backstop after removal already did.
    void teardown();

    // --- worker thread ---
    void runWorker();
    bool connectAndHandshake(std::string& error);
    void pumpLink();

    // --- protocol ---
    void onMessage(const daqjam::NativeMessage& message);
    void onDeviceInfo(const daqjam::NativeMessage& message);
    void onSignalConfig(const daqjam::NativeMessage& message);
    void onDataPacket(const daqjam::NativeMessage& message);
    void onFrameError(const std::string& reason);
    bool sendMessage(const std::vector<std::uint8_t>& nativeMessage);
    void resetStreamState();
    void setStatus(const std::string& message, bool error);

    // --- stream dump (unchanged in behaviour from the function block) ---
    enum DumpFormat : int
    {
        DumpRawWire = 0,
        DumpCsv = 1,
        DumpAnnotated = 2,
    };

    void initDumpProperties();
    void requestDumpActive(bool active);
    bool openDumpFile(std::string& error);
    void closeDumpFile();
    void writeRawDump(const std::uint8_t* data, std::size_t size);
    void writeCsvHeader();
    void writeCsvDump(const daqjam::DataPacketInfo& info, std::int64_t firstTick);
    void writeAnnotatedHeader();
    void writeAnnotatedMessage(const daqjam::NativeMessage& message);
    void writeAnnotatedFrameError(const std::string& reason);
    void writeAnnotatedSamples(const daqjam::DataPacketInfo& info);
    void publishDumpCounters();
    std::string resolveDumpPath(std::string& error) const;

    /// Set while the module itself is writing DumpActive, so the write handler
    /// does not re-enter requestDumpActive. Writing a property from inside its
    /// own handler is rejected by openDAQ, and the rejection propagated out of
    /// the caller's setPropertyValue as a thrown error.
    std::atomic<bool> suppressDumpActiveHandler{false};

    // Immutable after construction.
    ModuleInfoPtr moduleInfo;
    /// Exactly the string the device was created with. Reported verbatim in
    /// DeviceInfo rather than rebuilt from the transport, so that the value
    /// round-trips: rebuilding turned "daqjam://tcp:host:port" into
    /// "daqjam://tcp://host:port".
    std::string connectionString;
    std::string transport;
    daqjam::SerialPortInfo portInfo;

    // Properties, guarded by propertyMutex.
    std::mutex propertyMutex;
    unsigned baudRate{0};
    bool autoReconnect{false};

    // Worker thread state.
    std::unique_ptr<daqjam::ByteLink> link;
    std::atomic<bool> tornDown{false};
    std::atomic<bool> running{false};
    std::atomic<bool> reconfigure{false};
    std::thread worker;

    ChannelPtr channel;
    DaqJamUsbChannelImpl* channelImpl{nullptr};
    FolderConfigPtr aiFolder;

    // Identity reported by the firmware, when it does. Guarded by infoMutex
    // because onGetInfo can be called from any thread while the worker is
    // still handshaking.
    std::mutex infoMutex;
    std::optional<daqjam::DeviceInfo> firmwareInfo;

    // Stream state, worker thread only.
    bool haveConfig{false};
    bool subscribed{false};
    daqjam::SignalConfig deviceConfig;
    daqjam::WireSampleType wireSampleType{daqjam::WireSampleType::UInt16};
    std::int64_t sampleIndex{0};
    std::uint32_t lastPacketId{0};
    bool sawFirstPacket{false};
    std::uint64_t droppedPackets{0};

    /// Above this, a gap in the device's packet counter is not a plausible
    /// run of lost frames but a counter that went backwards. At the sample
    /// rates this device supports, even a link down for an hour stays far
    /// below it.
    static constexpr std::uint32_t maxPlausibleGap = 1u << 24;
    std::chrono::steady_clock::time_point startedAt{};

    // Dump state, guarded by dumpMutex.
    std::mutex dumpMutex;
    std::ofstream dumpStream;
    bool dumpOpen{false};
    bool dumpCsvHeaderWritten{false};
    bool dumpAnnotatedHeaderWritten{false};
    bool dumpSawConfig{false};
    std::uint64_t dumpMessageIndex{0};
    std::chrono::steady_clock::time_point dumpStartedAt{};
    int dumpFormat{DumpRawWire};
    std::string dumpPathRequested;
    std::string dumpPathActual;
    std::uint64_t dumpBytesWritten{0};
    std::uint64_t dumpRecordsWritten{0};
    std::chrono::steady_clock::time_point dumpCountersPublishedAt{};
};

END_NAMESPACE_DAQJAM_USB_MODULE
