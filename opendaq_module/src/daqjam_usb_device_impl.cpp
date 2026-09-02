#include <daqjam_usb_module/daqjam_usb_device_impl.h>

#include <opendaq/device_info_factory.h>
#include <opendaq/device_type_factory.h>
#include <coreobjects/callable_info_factory.h>
#include <coreobjects/property_object_protected_ptr.h>
#include <coretypes/procedure_factory.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <ctime>
#include <iomanip>
#include <sstream>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

namespace
{

// Property defaults live here and nowhere else: they are needed both in the
// device type's default config and on the device's own properties, and those
// two must not be able to disagree.
constexpr Int DEFAULT_BAUD_RATE = 115200;
constexpr Bool DEFAULT_AUTO_RECONNECT = True;

/// ISO-8601 UTC timestamp, used for the domain signal origin and DeviceInfo.
std::string isoTimestampNow()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);

    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif

    std::array<char, 32> buffer{};
    std::strftime(buffer.data(), buffer.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buffer.data());
}

/// "Arduino Uno (COM6)" -> "Arduino Uno". The port is already in the
/// connection string, so repeating it in the model is noise.
std::string stripPortSuffix(const std::string& description)
{
    const auto open = description.rfind(" (");
    if (open != std::string::npos && description.back() == ')')
        return description.substr(0, open);
    return description;
}

}  // namespace

// --- connection string ---------------------------------------------------

bool parseConnectionString(const std::string& connectionString, std::string& transport)
{
    const std::string prefix = std::string(DAQJAM_CONNECTION_PREFIX) + "://";
    if (connectionString.rfind(prefix, 0) != 0)
        return false;

    std::string rest = connectionString.substr(prefix.size());
    if (rest.empty())
        return false;

    // "daqjam://tcp:host:port" -> "tcp://host:port". Nesting a second "://"
    // inside the connection string upsets every URI parser that looks at it,
    // so the test-seam transport is spelled with a single colon here.
    const std::string tcpPrefix = "tcp:";
    if (rest.rfind(tcpPrefix, 0) == 0 && rest.rfind("tcp://", 0) != 0)
        rest = "tcp://" + rest.substr(tcpPrefix.size());

    transport = rest;
    return true;
}

std::string makeConnectionString(const std::string& port)
{
    return std::string(DAQJAM_CONNECTION_PREFIX) + "://" + port;
}

std::string toDaqJamTransport(const std::string& transport)
{
    const std::string tcpPrefix = "tcp://";
    if (transport.rfind(tcpPrefix, 0) == 0)
        return "tcp:" + transport.substr(tcpPrefix.size());
    return transport;
}

// --- type and discovery info --------------------------------------------

DeviceTypePtr DaqJamUsbDeviceImpl::CreateType(const ModuleInfoPtr& moduleInfo)
{
    auto defaultConfig = PropertyObject();
    defaultConfig.addProperty(IntProperty("BaudRate", DEFAULT_BAUD_RATE));
    defaultConfig.addProperty(BoolProperty("AutoReconnect", DEFAULT_AUTO_RECONNECT));
    defaultConfig.addProperty(StringProperty("DumpPath", ""));
    defaultConfig.addProperty(SelectionProperty(
        "DumpFormat", List<IString>("Raw wire bytes", "CSV samples", "Annotated packets"), 0));
    defaultConfig.addProperty(BoolProperty("DumpOnStart", False));

    auto type = DeviceType(DAQJAM_CONNECTION_PREFIX,
                           "DAQ Jam USB device",
                           "An Arduino running DAQ Jam firmware, reached over USB serial",
                           DAQJAM_CONNECTION_PREFIX,
                           defaultConfig);

    if (moduleInfo.assigned())
        checkErrorInfo(type.asPtr<IComponentTypePrivate>(true)->setModuleInfo(moduleInfo));
    return type;
}

DeviceInfoConfigPtr DaqJamUsbDeviceImpl::CreateDiscoveredInfo(const ModuleInfoPtr& moduleInfo,
                                                        const daqjam::SerialPortInfo& portInfo)
{
    auto info = DeviceInfoWithChanegableFields({"userName", "location"});

    const std::string model =
        portInfo.description.empty() ? "DAQ Jam device" : stripPortSuffix(portInfo.description);

    info.setName(model + " (" + portInfo.port + ")");
    info.setConnectionString(String(makeConnectionString(portInfo.port)));
    info.setManufacturer(String(portInfo.manufacturer.empty() ? "unknown"
                                                              : portInfo.manufacturer));
    info.setModel(String(model));

    // A genuine Uno R3 reports a factory-unique USB serial. A CH340 clone
    // reports none, and inventing one from the port name would produce an
    // identifier that changes when the board is plugged in elsewhere -- worse
    // than admitting it is unknown. The firmware can supply one instead.
    info.setSerialNumber(String(portInfo.usbSerial.empty() ? "unknown" : portInfo.usbSerial));
    info.setDeviceType(CreateType(moduleInfo));

    info.addProperty(StringProperty("SerialPort", String(portInfo.port)));
    if (portInfo.hasUsbId())
    {
        std::ostringstream usbId;
        usbId << std::hex << std::setw(4) << std::setfill('0') << portInfo.vid << ":"
              << std::setw(4) << std::setfill('0') << portInfo.pid;
        info.addProperty(StringProperty("UsbId", String(usbId.str())));
    }

    return info;
}

// --- construction --------------------------------------------------------

DaqJamUsbDeviceImpl::DaqJamUsbDeviceImpl(const ModuleInfoPtr& moduleInfo,
                                         const ContextPtr& ctx,
                                         const ComponentPtr& parent,
                                         const StringPtr& localId,
                                         const std::string& connectionString,
                                         const std::string& transport,
                                         const daqjam::SerialPortInfo& portInfo,
                                         const PropertyObjectPtr& config)
    : GenericDevice<>(ctx, parent, localId, nullptr, nullptr)
    , moduleInfo(moduleInfo)
    , connectionString(connectionString)
    , transport(transport)
    , portInfo(portInfo)
{
    initComponentStatus();
    initProperties(config);
    initIoFolderAndChannel();
    readProperties();

    startedAt = std::chrono::steady_clock::now();
    running = true;
    worker = std::thread([this] { runWorker(); });
}

DaqJamUsbDeviceImpl::~DaqJamUsbDeviceImpl()
{
    // Backstop: normally removedNoLock() already did this. A device that is
    // destroyed without being removed still has to let go of the port.
    teardown();
}

void DaqJamUsbDeviceImpl::removedNoLock()
{
    teardown();
    Device::removedNoLock();
}

void DaqJamUsbDeviceImpl::teardown()
{
    // Idempotent: removal and destruction both call this, and a device can be
    // destroyed after having been removed.
    if (tornDown.exchange(true))
        return;

    running = false;
    if (worker.joinable())
        worker.join();

    // Only now is nothing still reading or writing.
    if (link)
    {
        link->close();
        link.reset();
    }

    std::lock_guard<std::mutex> lock(dumpMutex);
    closeDumpFile();
}

void DaqJamUsbDeviceImpl::initProperties(const PropertyObjectPtr& config)
{
    const auto thisPtr = this->template borrowPtr<PropertyObjectPtr>();

    thisPtr.addProperty(IntProperty("BaudRate", DEFAULT_BAUD_RATE));
    thisPtr.getOnPropertyValueWrite("BaudRate") +=
        [this](PropertyObjectPtr&, PropertyValueEventArgsPtr&) { propertyChanged(); };

    thisPtr.addProperty(BoolProperty("AutoReconnect", DEFAULT_AUTO_RECONNECT));
    thisPtr.getOnPropertyValueWrite("AutoReconnect") +=
        [this](PropertyObjectPtr&, PropertyValueEventArgsPtr&) { propertyChanged(); };

    // Informational: the transport actually in use, so the device is never
    // ambiguous about which port it opened.
    thisPtr.addProperty(StringPropertyBuilder("Transport", String(transport))
                            .setReadOnly(True)
                            .build());
    // Live mirrors of what the firmware reported. These exist because openDAQ
    // caches DeviceInfo from the first onGetInfo call, which happens before the
    // handshake completes -- so the firmware's own model and version would
    // otherwise never be visible. That matters most on a clone board, whose USB
    // descriptor says "USB-SERIAL CH340" rather than what the board actually is.
    thisPtr.addProperty(
        StringPropertyBuilder("FirmwareVersion", "unknown").setReadOnly(True).build());
    thisPtr.addProperty(
        StringPropertyBuilder("FirmwareModel", "unknown").setReadOnly(True).build());

    initDumpProperties();

    if (config.assigned())
    {
        for (const auto& name : {"BaudRate", "AutoReconnect", "DumpPath", "DumpFormat"})
        {
            const auto key = String(name);
            if (config.hasProperty(key))
                objPtr.setPropertyValue(key, config.getPropertyValue(key));
        }

        // DumpOnStart exists only in the creation config: "begin recording
        // immediately" is a decision made once, at creation. Applied last so
        // DumpPath and DumpFormat are already in place.
        if (config.hasProperty(String("DumpOnStart")) &&
            static_cast<bool>(config.getPropertyValue(String("DumpOnStart"))))
        {
            objPtr.setPropertyValue(String("DumpActive"), True);
        }
    }
}

void DaqJamUsbDeviceImpl::initIoFolderAndChannel()
{
    aiFolder = this->addIoFolder("AI", ioFolder);
    channel = createAndAddChannel<DaqJamUsbChannelImpl>(aiFolder, "AI0");
    channelImpl = static_cast<DaqJamUsbChannelImpl*>(channel.getObject());
}

void DaqJamUsbDeviceImpl::readProperties()
{
    const auto thisPtr = this->template borrowPtr<PropertyObjectPtr>();
    std::lock_guard<std::mutex> lock(propertyMutex);
    baudRate = static_cast<unsigned>(static_cast<Int>(thisPtr.getPropertyValue("BaudRate")));
    autoReconnect = static_cast<bool>(thisPtr.getPropertyValue("AutoReconnect"));
}

void DaqJamUsbDeviceImpl::propertyChanged()
{
    readProperties();
    reconfigure = true;
}

// --- device info ---------------------------------------------------------

DeviceInfoPtr DaqJamUsbDeviceImpl::onGetInfo()
{
    auto info = CreateDiscoveredInfo(moduleInfo, portInfo);

    // Report the string we were actually created with, not one rebuilt from
    // the transport.
    info.setConnectionString(String(connectionString));

    std::lock_guard<std::mutex> lock(infoMutex);
    if (firmwareInfo.has_value())
    {
        // The firmware's own model always wins: it knows what board it is,
        // whereas the USB descriptor only knows what bridge chip it has.
        if (!firmwareInfo->model.empty())
            info.setModel(String(firmwareInfo->model));

        // Its serial only wins when the USB descriptor gave nothing. A genuine
        // Uno's factory serial is a better identifier than a constant compiled
        // into every copy of the sketch.
        if (!firmwareInfo->serial.empty() && portInfo.usbSerial.empty())
            info.setSerialNumber(String(firmwareInfo->serial));

        info.addProperty(StringProperty("FirmwareVersion",
                                        String(firmwareInfo->firmwareVersion())));
        info.addProperty(StringProperty(
            "TransportRevision", String(std::to_string(firmwareInfo->protocolVersion))));
    }
    return info;
}

void DaqJamUsbDeviceImpl::rebuildDeviceInfo()
{
    // Mirror the firmware's identity into read-only properties, so a property
    // grid shows it even though DeviceInfo itself was cached before the
    // handshake finished.
    std::string version = "unknown";
    std::string model = "unknown";
    {
        std::lock_guard<std::mutex> lock(infoMutex);
        if (firmwareInfo.has_value())
        {
            version = firmwareInfo->firmwareVersion();
            if (!firmwareInfo->model.empty())
                model = firmwareInfo->model;
        }
    }
    try
    {
        const auto guarded = objPtr.asPtr<IPropertyObjectProtected>(true);
        guarded.setProtectedPropertyValue("FirmwareVersion", String(version));
        guarded.setProtectedPropertyValue("FirmwareModel", String(model));
    }
    catch (...)
    {
        // Never let reporting take the worker thread down.
    }
}

std::uint64_t DaqJamUsbDeviceImpl::onGetTicksSinceOrigin()
{
    // One domain tick is one sample period, so the sample index *is* the tick
    // count and it agrees exactly with what the signals publish. Returning a
    // host-clock reading instead would disagree with the data.
    return static_cast<std::uint64_t>(sampleIndex < 0 ? 0 : sampleIndex);
}

void DaqJamUsbDeviceImpl::setStatus(const std::string& message, bool error)
{
    try
    {
        setComponentStatusWithMessage(error ? ComponentStatus::Error : ComponentStatus::Ok,
                                      String(message));
    }
    catch (...)
    {
        // Status reporting must never take the worker thread down.
    }
}

void DaqJamUsbDeviceImpl::resetStreamState()
{
    haveConfig = false;
    subscribed = false;
    sampleIndex = 0;
    lastPacketId = 0;
    sawFirstPacket = false;
    droppedPackets = 0;
}

bool DaqJamUsbDeviceImpl::sendMessage(const std::vector<std::uint8_t>& nativeMessage)
{
    if (!link)
        return false;
    const auto frame = daqjam::encodeFrame(nativeMessage);
    return link->write(frame.data(), frame.size());
}

// --- protocol ------------------------------------------------------------

void DaqJamUsbDeviceImpl::onFrameError(const std::string& reason)
{
    writeAnnotatedFrameError(reason);
    setStatus("frame error: " + reason, false);
}

void DaqJamUsbDeviceImpl::onDeviceInfo(const daqjam::NativeMessage& message)
{
    daqjam::DeviceInfo info;
    std::string error;
    if (!daqjam::parseDeviceInfo(message.payload.data(), message.payload.size(), info, error))
    {
        setStatus("bad device info: " + error, true);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(infoMutex);
        firmwareInfo = info;
    }
    rebuildDeviceInfo();

    std::ostringstream status;
    status << "device: " << info.model << " firmware " << info.firmwareVersion()
           << " (transport revision " << unsigned(info.protocolVersion) << ")";
    setStatus(status.str(), false);
}

void DaqJamUsbDeviceImpl::onSignalConfig(const daqjam::NativeMessage& message)
{
    daqjam::SignalConfig config;
    std::string error;
    if (!daqjam::parseSignalConfig(message.payload.data(), message.payload.size(), config, error))
    {
        setStatus("bad signal config: " + error, true);
        return;
    }

    deviceConfig = config;
    wireSampleType = config.sampleType;
    haveConfig = true;

    if (channelImpl != nullptr)
        channelImpl->setDescriptors(config, isoTimestampNow());

    std::ostringstream status;
    status << "signal '" << config.name << "' id=" << config.numericId << ", "
           << config.sampleRateNum << "/" << config.sampleRateDen << " Hz ("
           << config.sampleRateHz() << " S/s), " << config.samplesPerPacket
           << " samples/packet";
    setStatus(status.str(), false);

    std::array<std::uint8_t, 4> idBytes{};
    std::memcpy(idBytes.data(), &config.numericId, 4);
    if (!sendMessage(daqjam::makeNativeMessage(
            daqjam::PayloadType::SubscribeCommand, idBytes.data(), idBytes.size())))
    {
        setStatus("failed to send SUBSCRIBE_COMMAND", true);
    }
}

void DaqJamUsbDeviceImpl::onDataPacket(const daqjam::NativeMessage& message)
{
    if (!haveConfig)
        return;

    daqjam::DataPacketInfo info;
    std::string error;
    if (!daqjam::parseDataPacket(
            message.payload.data(), message.payload.size(), wireSampleType, info, error))
    {
        setStatus("bad data packet: " + error, true);
        return;
    }

    if (info.signalId != deviceConfig.numericId)
        return;

    // Data that arrives before this session's SUBSCRIBE_ACK is not ours: it is
    // the tail of a previous session still in flight, which happens whenever a
    // device is removed and re-added, or a proxied link hands over between
    // hosts. Baselining the packet counter from one of those made the real
    // session's first packet look like the counter had gone backwards.
    if (!subscribed)
        return;

    // A gap in the device's monotonic packet id means the link dropped a frame.
    // Advance the domain by the samples we believe were lost, so timestamps
    // stay aligned with the device's real acquisition instead of silently
    // compressing time.
    if (sawFirstPacket)
    {
        const std::uint32_t expected = lastPacketId + 1;
        if (info.packetId != expected)
        {
            // Modular arithmetic, so the device's counter may wrap without
            // being noticed as a gap. But it also means a counter that goes
            // *backwards* -- which is what a device restarting its session
            // does -- comes out as a gap of nearly 2^32. Reporting that as
            // dropped packets is worse than useless, and advancing the domain
            // by it would push timestamps years into the future.
            const std::uint32_t gap = info.packetId - expected;
            if (gap > maxPlausibleGap)
            {
                // Re-baseline rather than reset: the domain has to stay
                // monotonic, so time continues from where it had reached.
                setStatus("stream restarted at packet " + std::to_string(info.packetId), false);
            }
            else
            {
                droppedPackets += gap;
                sampleIndex += static_cast<std::int64_t>(gap) * deviceConfig.samplesPerPacket;
                setStatus("dropped " + std::to_string(droppedPackets) + " packet(s)", false);
            }
        }
    }
    lastPacketId = info.packetId;
    sawFirstPacket = true;

    if (info.sampleCount == 0)
        return;

    writeCsvDump(info, sampleIndex);

    if (channelImpl != nullptr && !channelImpl->publish(info, sampleIndex))
    {
        setStatus("packet allocation failed", true);
        return;
    }

    sampleIndex += info.sampleCount;
}

void DaqJamUsbDeviceImpl::onMessage(const daqjam::NativeMessage& message)
{
    writeAnnotatedMessage(message);

    switch (message.type)
    {
        case daqjam::PayloadType::DaqJamDeviceInfo:
            onDeviceInfo(message);
            break;

        case daqjam::PayloadType::DaqJamSignalConfig:
            onSignalConfig(message);
            break;

        case daqjam::PayloadType::DaqJamData:
            onDataPacket(message);
            break;

        case daqjam::PayloadType::SubscribeAck:
            subscribed = true;
            setStatus("subscribed, streaming", false);
            break;

        case daqjam::PayloadType::UnsubscribeAck:
            subscribed = false;
            setStatus("unsubscribed", false);
            break;

        case daqjam::PayloadType::InitDone:
            if (!haveConfig)
                setStatus("device reported INIT_DONE but sent no signal config", true);
            break;

        case daqjam::PayloadType::SignalUnavailable:
            subscribed = false;
            haveConfig = false;
            setStatus("device withdrew its signal", true);
            break;

        default:
            break;
    }
}

bool DaqJamUsbDeviceImpl::connectAndHandshake(std::string& error)
{
    unsigned baud;
    {
        std::lock_guard<std::mutex> lock(propertyMutex);
        baud = baudRate;
    }

    link = daqjam::makeByteLink(transport, baud, error);
    if (!link)
        return false;

    if (!link->open(error))
    {
        link.reset();
        return false;
    }

    resetStreamState();
    setStatus("connected to " + link->describe() + ", requesting device info", false);

    if (!sendMessage(daqjam::makeNativeMessage(daqjam::PayloadType::InitRequest)))
    {
        error = "cannot write INIT_REQUEST to " + link->describe();
        link->close();
        link.reset();
        return false;
    }
    return true;
}

void DaqJamUsbDeviceImpl::pumpLink()
{
    daqjam::FrameReader reader([this](const daqjam::NativeMessage& m) { onMessage(m); },
                               [this](const std::string& e) { onFrameError(e); });

    std::array<std::uint8_t, 1024> buffer{};
    auto lastInitRequest = std::chrono::steady_clock::now();

    while (running && !reconfigure)
    {
        const auto got = link->read(buffer.data(), buffer.size(), 100);
        if (got < 0)
        {
            setStatus("link lost on " + link->describe(), true);
            return;
        }
        if (got > 0)
        {
            // Dump before decoding, so a raw capture is the genuine
            // device-to-host byte stream.
            writeRawDump(buffer.data(), static_cast<std::size_t>(got));
            reader.feed(buffer.data(), static_cast<std::size_t>(got));
        }
        publishDumpCounters();

        // Keep asking until the device describes itself. Opening a COM port
        // asserts DTR, which resets an Arduino, and its bootloader then eats
        // one to two seconds of input -- so the first INIT_REQUEST is normally
        // discarded and a host that asks once would wait forever.
        if (!haveConfig)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - lastInitRequest >= std::chrono::milliseconds(500))
            {
                if (!sendMessage(
                        daqjam::makeNativeMessage(daqjam::PayloadType::InitRequest)))
                {
                    setStatus("link lost while re-sending INIT_REQUEST", true);
                    return;
                }
                lastInitRequest = now;
            }
        }
    }
}

void DaqJamUsbDeviceImpl::runWorker()
{
    using namespace std::chrono_literals;

    while (running)
    {
        reconfigure = false;

        std::string error;
        if (!connectAndHandshake(error))
        {
            setStatus(error, true);

            bool retry;
            {
                std::lock_guard<std::mutex> lock(propertyMutex);
                retry = autoReconnect;
            }
            if (!retry)
                return;

            for (int i = 0; i < 20 && running && !reconfigure; ++i)
                std::this_thread::sleep_for(100ms);
            continue;
        }

        pumpLink();

        if (link)
        {
            link->close();
            link.reset();
        }

        bool retry;
        {
            std::lock_guard<std::mutex> lock(propertyMutex);
            retry = autoReconnect;
        }
        if (!retry && !reconfigure)
            return;

        for (int i = 0; i < 5 && running && !reconfigure; ++i)
            std::this_thread::sleep_for(100ms);
    }
}

// --- stream dump ---------------------------------------------------------
//
// Ported unchanged from the function block this device replaces: the same
// three formats, the same start/stop controls, the same rate-limited
// counters. Only the owner changed.

void DaqJamUsbDeviceImpl::initDumpProperties()
{
    const auto thisPtr = this->template borrowPtr<PropertyObjectPtr>();

    // Where to write. Empty means "pick a timestamped name in the process
    // working directory", which is reported back through DumpFilePath so the
    // file is never mysterious.
    thisPtr.addProperty(StringProperty("DumpPath", ""));

    thisPtr.addProperty(SelectionProperty(
        "DumpFormat",
        List<IString>("Raw wire bytes", "CSV samples", "Annotated packets"),
        static_cast<Int>(DumpRawWire)));

    // The start/stop control. A Bool renders as a checkbox in a property grid
    // and is the natural handle for scripting: fb.set_property_value(...).
    thisPtr.addProperty(BoolProperty("DumpActive", False));
    thisPtr.getOnPropertyValueWrite("DumpActive") +=
        [this](PropertyObjectPtr&, PropertyValueEventArgsPtr& args)
    {
        if (suppressDumpActiveHandler)
            return;  // this write came from the module itself
        requestDumpActive(static_cast<bool>(args.getValue()));
    };

    // openDAQ GUIs render a Procedure property as a real push button, so these
    // give the GUI actual Start and Stop buttons rather than a checkbox.
    //
    // They deliberately write DumpActive rather than calling requestDumpActive
    // directly. Going through the property is what keeps the two controls in
    // agreement: calling straight through opened the file but left DumpActive
    // reading false, so the GUI checkbox and any script polling it disagreed
    // with what was actually happening.
    thisPtr.addProperty(FunctionProperty("StartDump", ProcedureInfo(), True));
    thisPtr.setPropertyValue("StartDump", Procedure([this] {
        objPtr.setPropertyValue(String("DumpActive"), True);
    }));

    thisPtr.addProperty(FunctionProperty("StopDump", ProcedureInfo(), True));
    thisPtr.setPropertyValue("StopDump", Procedure([this] {
        objPtr.setPropertyValue(String("DumpActive"), False);
    }));

    // Informational, written only from inside the module.
    thisPtr.addProperty(StringPropertyBuilder("DumpFilePath", "").setReadOnly(True).build());
    thisPtr.addProperty(IntPropertyBuilder("DumpBytesWritten", 0).setReadOnly(True).build());
    thisPtr.addProperty(IntPropertyBuilder("DumpRecordsWritten", 0).setReadOnly(True).build());
}

std::string DaqJamUsbDeviceImpl::resolveDumpPath(std::string& error) const
{
    namespace fs = std::filesystem;

    // Auto-name. Seconds resolution is enough to keep successive runs apart,
    // and the extension says which format it is so a .bin is never mistaken
    // for CSV.
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    std::array<char, 32> stamp{};
    std::strftime(stamp.data(), stamp.size(), "%Y%m%d_%H%M%S", &local);

    std::string generated = "daqjam_dump_";
    generated += stamp.data();
    if (dumpFormat == DumpCsv)
        generated += ".csv";
    else if (dumpFormat == DumpAnnotated)
        generated += ".txt";
    else
        generated += ".bin";

    std::error_code ec;

    // Empty: a generated name in the process working directory. Which is not
    // where a GUI user would guess, so the resolved absolute path is reported
    // back through DumpFilePath.
    if (dumpPathRequested.empty())
        return (fs::current_path(ec) / generated).string();

    fs::path requested = fs::u8path(dumpPathRequested);

    // A directory is the natural thing to type -- "put the dumps in here" --
    // and handing it to ofstream simply fails, which is what the earlier
    // version did. Treat it as a directory and generate a name inside it.
    const bool looksLikeDirectory =
        fs::is_directory(requested, ec) || dumpPathRequested.back() == '/' ||
        dumpPathRequested.back() == '\\';

    if (looksLikeDirectory)
        requested /= generated;

    // Create any missing parent directories rather than failing on a path the
    // user reasonably expects to work.
    const fs::path parent = requested.parent_path();
    if (!parent.empty() && !fs::exists(parent, ec))
    {
        fs::create_directories(parent, ec);
        if (ec)
        {
            error = "cannot create directory '" + parent.string() + "': " + ec.message();
            return {};
        }
    }

    // Report an absolute path: a relative one is ambiguous once the host
    // process's working directory is not the one the user was thinking of.
    auto absolute = fs::absolute(requested, ec);
    if (ec)
        return requested.string();
    return absolute.lexically_normal().string();
}

bool DaqJamUsbDeviceImpl::openDumpFile(std::string& error)
{
    // caller holds dumpMutex
    const std::string path = resolveDumpPath(error);
    if (path.empty())
        return false;  // resolveDumpPath already explained why

    const auto mode = (dumpFormat == DumpCsv) ? std::ios::out
                                              : (std::ios::out | std::ios::binary);
    dumpStream.open(path, mode | std::ios::trunc);
    if (!dumpStream.is_open())
    {
        // Say why, not just that. The usual causes are a path inside a
        // directory that does not exist, a read-only location, or a name that
        // is already an existing directory.
        std::error_code ec;
        std::string why = "cannot open dump file '" + path + "'";
        if (std::filesystem::is_directory(path, ec))
            why += ": that path is a directory";
        else if (!std::filesystem::exists(std::filesystem::path(path).parent_path(), ec))
            why += ": its directory does not exist";
        else
            why += ": permission denied or the name is not writable";
        error = why;
        return false;
    }

    dumpPathActual = path;
    dumpOpen = true;
    dumpCsvHeaderWritten = false;
    dumpAnnotatedHeaderWritten = false;
    dumpMessageIndex = 0;
    dumpStartedAt = std::chrono::steady_clock::now();
    // A dump opened after the handshake still knows the sample type, so the
    // annotated writer can decode data packets from the first record.
    dumpSawConfig = haveConfig;
    dumpBytesWritten = 0;
    dumpRecordsWritten = 0;
    return true;
}

void DaqJamUsbDeviceImpl::closeDumpFile()
{
    // caller holds dumpMutex
    if (dumpStream.is_open())
    {
        dumpStream.flush();
        dumpStream.close();
    }
    dumpOpen = false;
}

void DaqJamUsbDeviceImpl::requestDumpActive(bool active)
{
    std::string error;
    std::string path;
    std::uint64_t bytes = 0;
    std::uint64_t records = 0;
    bool opened = false;

    {
        std::lock_guard<std::mutex> lock(dumpMutex);

        if (active == dumpOpen)
            return;  // already in the requested state

        if (active)
        {
            const auto thisPtr = this->template borrowPtr<PropertyObjectPtr>();
            dumpPathRequested = static_cast<std::string>(thisPtr.getPropertyValue("DumpPath"));
            dumpFormat = static_cast<int>(static_cast<Int>(thisPtr.getPropertyValue("DumpFormat")));

            if (!openDumpFile(error))
            {
                // Put DumpActive back to false so the reported state matches
                // reality rather than claiming a recording that is not
                // running. This runs *inside* the DumpActive write handler, so
                // it must be suppressed against re-entry and must not let an
                // exception escape: openDAQ rejects a property write from
                // within that property's own handler, and the rejection used
                // to propagate out of the caller's setPropertyValue as a
                // thrown "Failed to set property value" error -- turning a bad
                // path into an exception instead of a reported status.
                suppressDumpActiveHandler = true;
                try
                {
                    objPtr.asPtr<IPropertyObjectProtected>(true)
                        .setProtectedPropertyValue("DumpActive", False);
                }
                catch (...)
                {
                }
                suppressDumpActiveHandler = false;
            }
            else
            {
                opened = true;
                path = dumpPathActual;
            }
        }
        else
        {
            bytes = dumpBytesWritten;
            records = dumpRecordsWritten;
            path = dumpPathActual;
            closeDumpFile();
        }
    }

    const auto protectedPtr = objPtr.asPtr<IPropertyObjectProtected>(true);

    if (active)
    {
        if (opened)
        {
            protectedPtr.setProtectedPropertyValue("DumpFilePath", String(path));
            protectedPtr.setProtectedPropertyValue("DumpBytesWritten", 0);
            protectedPtr.setProtectedPropertyValue("DumpRecordsWritten", 0);
            setStatus("dumping to " + path, false);
        }
        else
        {
            // Clear the reported path and counters: leaving the previous run's
            // values in place made a failed start look like it had recorded
            // something, to a different file than the one asked for.
            try
            {
                const auto guarded = objPtr.asPtr<IPropertyObjectProtected>(true);
                guarded.setProtectedPropertyValue("DumpFilePath", String(""));
                guarded.setProtectedPropertyValue("DumpBytesWritten", 0);
                guarded.setProtectedPropertyValue("DumpRecordsWritten", 0);
            }
            catch (...)
            {
            }
            setStatus(error, true);
        }
        return;
    }

    protectedPtr.setProtectedPropertyValue("DumpBytesWritten", static_cast<Int>(bytes));
    protectedPtr.setProtectedPropertyValue("DumpRecordsWritten", static_cast<Int>(records));

    std::ostringstream done;
    const char* unit = (dumpFormat == DumpCsv) ? " samples)"
                     : (dumpFormat == DumpAnnotated) ? " messages)"
                                                     : " frames)";
    done << "dump stopped: " << path << " (" << bytes << " bytes, " << records << unit;
    setStatus(done.str(), false);
}

void DaqJamUsbDeviceImpl::publishDumpCounters()
{
    // Publishing on every packet would fire a property-changed event ~60 times
    // a second for no benefit, so this is rate limited.
    std::uint64_t bytes;
    std::uint64_t records;
    {
        std::lock_guard<std::mutex> lock(dumpMutex);
        if (!dumpOpen)
            return;

        const auto now = std::chrono::steady_clock::now();
        if (now - dumpCountersPublishedAt < std::chrono::milliseconds(500))
            return;
        dumpCountersPublishedAt = now;

        bytes = dumpBytesWritten;
        records = dumpRecordsWritten;

        // Flush on the same tick. Without this the file sits at zero bytes on
        // disk for as long as the ofstream buffer holds the data, so anyone
        // watching the file -- or tailing it -- sees nothing happening even
        // though the counters are climbing.
        dumpStream.flush();
    }

    try
    {
        const auto protectedPtr = objPtr.asPtr<IPropertyObjectProtected>(true);
        protectedPtr.setProtectedPropertyValue("DumpBytesWritten", static_cast<Int>(bytes));
        protectedPtr.setProtectedPropertyValue("DumpRecordsWritten", static_cast<Int>(records));
    }
    catch (...)
    {
        // Reporting progress must never take the worker thread down.
    }
}

void DaqJamUsbDeviceImpl::writeRawDump(const std::uint8_t* data, std::size_t size)
{
    std::lock_guard<std::mutex> lock(dumpMutex);
    if (!dumpOpen || dumpFormat != DumpRawWire || size == 0)
        return;

    dumpStream.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    if (!dumpStream)
    {
        closeDumpFile();
        return;
    }
    dumpBytesWritten += size;

    // Count delimiters as a cheap proxy for frames, so the record count means
    // something without decoding the stream twice.
    for (std::size_t i = 0; i < size; ++i)
    {
        if (data[i] == daqjam::FRAME_DELIMITER)
            ++dumpRecordsWritten;
    }
}

void DaqJamUsbDeviceImpl::writeCsvHeader()
{
    // caller holds dumpMutex
    dumpStream << "# DAQ Jam raw stream dump\n";
    dumpStream << "# signal=" << deviceConfig.name << " id=" << deviceConfig.numericId << "\n";
    dumpStream << "# sample_rate=" << deviceConfig.sampleRateNum << "/"
               << deviceConfig.sampleRateDen << " Hz (" << deviceConfig.sampleRateHz()
               << " S/s)\n";
    dumpStream << "# range=" << deviceConfig.rangeLow << ".." << deviceConfig.rangeHigh
               << " unit=" << daqjam::unitSymbol(deviceConfig.unitCode)
               << " raw_counts=" << (deviceConfig.rawCounts() ? 1 : 0) << "\n";
    dumpStream << "tick,value\n";
    dumpCsvHeaderWritten = true;
}

void DaqJamUsbDeviceImpl::writeCsvDump(const daqjam::DataPacketInfo& info, std::int64_t firstTick)
{
    std::lock_guard<std::mutex> lock(dumpMutex);
    if (!dumpOpen || dumpFormat != DumpCsv || info.sampleCount == 0)
        return;

    if (!dumpCsvHeaderWritten)
        writeCsvHeader();

    const std::size_t width = daqjam::sampleWidth(wireSampleType);

    for (std::uint16_t n = 0; n < info.sampleCount; ++n)
    {
        const std::uint8_t* p = info.samples + static_cast<std::size_t>(n) * width;
        dumpStream << (firstTick + n) << ',';

        switch (wireSampleType)
        {
            case daqjam::WireSampleType::UInt16:
            {
                std::uint16_t v;
                std::memcpy(&v, p, 2);
                dumpStream << v;
                break;
            }
            case daqjam::WireSampleType::Int16:
            {
                std::int16_t v;
                std::memcpy(&v, p, 2);
                dumpStream << v;
                break;
            }
            case daqjam::WireSampleType::UInt8:
                dumpStream << static_cast<unsigned>(*p);
                break;
            case daqjam::WireSampleType::Int8:
                dumpStream << static_cast<int>(static_cast<std::int8_t>(*p));
                break;
            case daqjam::WireSampleType::UInt32:
            {
                std::uint32_t v;
                std::memcpy(&v, p, 4);
                dumpStream << v;
                break;
            }
            case daqjam::WireSampleType::Int32:
            {
                std::int32_t v;
                std::memcpy(&v, p, 4);
                dumpStream << v;
                break;
            }
            case daqjam::WireSampleType::Float32:
            {
                float v;
                std::memcpy(&v, p, 4);
                dumpStream << v;
                break;
            }
            case daqjam::WireSampleType::Float64:
            {
                double v;
                std::memcpy(&v, p, 8);
                dumpStream << v;
                break;
            }
        }
        dumpStream << '\n';
    }

    if (!dumpStream)
    {
        closeDumpFile();
        return;
    }
    dumpRecordsWritten += info.sampleCount;
    dumpBytesWritten = static_cast<std::uint64_t>(dumpStream.tellp());
}

void DaqJamUsbDeviceImpl::writeAnnotatedHeader()
{
    // caller holds dumpMutex
    dumpStream << "# DAQ Jam annotated packet dump\n";
    dumpStream << "# transport revision " << unsigned(daqjam::TRANSPORT_REVISION) << "\n";
    dumpStream << "# started " << isoTimestampNow() << "\n";
    dumpStream << "#\n";
    dumpStream << "# One record per Native Streaming message, in arrival order:\n";
    dumpStream << "#   [#seq +elapsed] NAME (type N, P B payload)\n";
    dumpStream << "# followed by that payload's decoded fields. Only frames that\n";
    dumpStream << "# passed their CRC appear as messages; rejected ones appear as\n";
    dumpStream << "# BAD FRAME lines, so damage is visible rather than silent.\n";
    dumpAnnotatedHeaderWritten = true;
}

void DaqJamUsbDeviceImpl::writeAnnotatedSamples(const daqjam::DataPacketInfo& info)
{
    // caller holds dumpMutex
    const std::size_t width = daqjam::sampleWidth(wireSampleType);
    if (width == 0)
        return;

    dumpStream << "    samples          =";
    for (std::uint16_t n = 0; n < info.sampleCount; ++n)
    {
        // Wrap, so a 16-sample packet stays readable instead of running off
        // the side of the file.
        if (n != 0 && (n % 8) == 0)
            dumpStream << "\n                      ";

        const std::uint8_t* q = info.samples + static_cast<std::size_t>(n) * width;
        switch (wireSampleType)
        {
            case daqjam::WireSampleType::UInt16:
            {
                std::uint16_t v;
                std::memcpy(&v, q, 2);
                dumpStream << ' ' << v;
                break;
            }
            case daqjam::WireSampleType::Int16:
            {
                std::int16_t v;
                std::memcpy(&v, q, 2);
                dumpStream << ' ' << v;
                break;
            }
            case daqjam::WireSampleType::UInt8:
                dumpStream << ' ' << unsigned(*q);
                break;
            case daqjam::WireSampleType::Int8:
                dumpStream << ' ' << int(static_cast<std::int8_t>(*q));
                break;
            case daqjam::WireSampleType::UInt32:
            {
                std::uint32_t v;
                std::memcpy(&v, q, 4);
                dumpStream << ' ' << v;
                break;
            }
            case daqjam::WireSampleType::Int32:
            {
                std::int32_t v;
                std::memcpy(&v, q, 4);
                dumpStream << ' ' << v;
                break;
            }
            case daqjam::WireSampleType::Float32:
            {
                float v;
                std::memcpy(&v, q, 4);
                dumpStream << ' ' << v;
                break;
            }
            case daqjam::WireSampleType::Float64:
            {
                double v;
                std::memcpy(&v, q, 8);
                dumpStream << ' ' << v;
                break;
            }
        }
    }
    dumpStream << "\n";
}

void DaqJamUsbDeviceImpl::writeAnnotatedMessage(const daqjam::NativeMessage& message)
{
    std::lock_guard<std::mutex> lock(dumpMutex);
    if (!dumpOpen || dumpFormat != DumpAnnotated)
        return;

    if (!dumpAnnotatedHeaderWritten)
        writeAnnotatedHeader();

    const auto elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - dumpStartedAt).count();

    // unsetf() alone restores the float *format* but not the precision, and a
    // leftover precision of 3 renders 1023 as "1.02e+03". Save and restore both.
    const auto savedFlags = dumpStream.flags();
    const auto savedPrecision = dumpStream.precision();

    ++dumpMessageIndex;
    dumpStream << "\n[#" << dumpMessageIndex << " +" << std::fixed << std::setprecision(3)
               << elapsed << "s] " << daqjam::payloadTypeName(message.type) << " (type "
               << unsigned(static_cast<std::uint8_t>(message.type)) << ", "
               << message.payload.size() << " B payload)\n";

    dumpStream.flags(savedFlags);
    dumpStream.precision(savedPrecision);

    const auto* payload = message.payload.data();
    const auto size = message.payload.size();

    switch (message.type)
    {
        case daqjam::PayloadType::DaqJamDeviceInfo:
        {
            daqjam::DeviceInfo info;
            std::string error;
            if (!daqjam::parseDeviceInfo(payload, size, info, error))
            {
                dumpStream << "    <malformed: " << error << ">\n";
                break;
            }
            dumpStream << "    protocolVersion  = " << unsigned(info.protocolVersion) << "\n";
            dumpStream << "    firmwareVersion  = " << info.firmwareVersion() << "\n";
            dumpStream << "    model            = \"" << info.model << "\" (" << info.model.size()
                       << " B)\n";
            dumpStream << "    serial           = \"" << info.serial << "\" ("
                       << info.serial.size() << " B)";
            if (info.serial.empty())
                dumpStream << "  <- none reported; host uses the USB descriptor";
            dumpStream << "\n";
            break;
        }

        case daqjam::PayloadType::DaqJamSignalConfig:
        {
            daqjam::SignalConfig config;
            std::string error;
            if (!daqjam::parseSignalConfig(payload, size, config, error))
            {
                dumpStream << "    <malformed: " << error << ">\n";
                break;
            }
            dumpSawConfig = true;
            dumpStream << "    numericId        = " << config.numericId << "\n";
            dumpStream << "    name             = \"" << config.name << "\" ("
                       << config.name.size() << " B)\n";
            dumpStream << "    protocolVersion  = " << unsigned(config.protocolVersion) << "\n";
            dumpStream << "    sampleType       = "
                       << unsigned(static_cast<std::uint8_t>(config.sampleType)) << " ("
                       << daqjam::sampleTypeName(config.sampleType) << ", "
                       << daqjam::sampleWidth(config.sampleType) << " B)\n";
            dumpStream << "    unitCode         = "
                       << unsigned(static_cast<std::uint8_t>(config.unitCode)) << " ("
                       << daqjam::unitSymbol(config.unitCode) << ")\n";
            dumpStream << "    flags            = 0x" << std::hex << unsigned(config.flags)
                       << std::dec << (config.rawCounts() ? " (raw ADC counts)" : "") << "\n";
            dumpStream << "    sampleRateNum    = " << config.sampleRateNum << "\n";
            dumpStream << "    sampleRateDen    = " << config.sampleRateDen << "  -> "
                       << config.sampleRateHz() << " S/s exact\n";
            dumpStream << "    rangeLow         = " << config.rangeLow << "\n";
            dumpStream << "    rangeHigh        = " << config.rangeHigh << "\n";
            dumpStream << "    samplesPerPacket = " << config.samplesPerPacket << "\n";
            break;
        }

        case daqjam::PayloadType::DaqJamData:
        {
            if (!dumpSawConfig)
            {
                // Honest about what it cannot know: with no config in this
                // capture the sample type is unknown, so nothing is invented.
                dumpStream << "    <no signal config in this capture: sample type "
                              "unknown, samples not decoded>\n";
                break;
            }
            daqjam::DataPacketInfo info;
            std::string error;
            if (!daqjam::parseDataPacket(payload, size, wireSampleType, info, error))
            {
                dumpStream << "    <malformed: " << error << ">\n";
                break;
            }
            dumpStream << "    signalId         = " << info.signalId << "\n";
            dumpStream << "    packetId         = " << info.packetId << "\n";
            dumpStream << "    sampleCount      = " << info.sampleCount << "\n";
            dumpStream << "    sampleBytes      = " << info.sampleBytes << "\n";
            writeAnnotatedSamples(info);
            break;
        }

        case daqjam::PayloadType::SubscribeAck:
        case daqjam::PayloadType::UnsubscribeAck:
        case daqjam::PayloadType::SubscribeCommand:
        case daqjam::PayloadType::UnsubscribeCommand:
        {
            if (size >= 4)
            {
                std::uint32_t id;
                std::memcpy(&id, payload, 4);
                dumpStream << "    signalId         = " << id << "\n";
            }
            break;
        }

        case daqjam::PayloadType::InitDone:
        case daqjam::PayloadType::InitRequest:
            dumpStream << "    (no payload)\n";
            break;

        default:
            if (size != 0)
                dumpStream << "    (" << size << " undecoded payload bytes)\n";
            break;
    }

    if (!dumpStream)
    {
        closeDumpFile();
        return;
    }
    ++dumpRecordsWritten;
    dumpBytesWritten = static_cast<std::uint64_t>(dumpStream.tellp());
}

void DaqJamUsbDeviceImpl::writeAnnotatedFrameError(const std::string& reason)
{
    std::lock_guard<std::mutex> lock(dumpMutex);
    if (!dumpOpen || dumpFormat != DumpAnnotated)
        return;

    if (!dumpAnnotatedHeaderWritten)
        writeAnnotatedHeader();

    const auto elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - dumpStartedAt).count();
    const auto savedFlags = dumpStream.flags();
    const auto savedPrecision = dumpStream.precision();
    dumpStream << "\n[#-- +" << std::fixed << std::setprecision(3) << elapsed
               << "s] BAD FRAME: " << reason << "\n";
    dumpStream.flags(savedFlags);
    dumpStream.precision(savedPrecision);
}

END_NAMESPACE_DAQJAM_USB_MODULE
