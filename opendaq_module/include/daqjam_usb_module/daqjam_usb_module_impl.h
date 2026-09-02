#pragma once
#include <daqjam_usb_module/common.h>
#include <daqjam_usb_module/serial_enumerator.h>
#include <opendaq/module_impl.h>

#include <mutex>
#include <string>
#include <vector>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

/**
 * Module exposing DAQ Jam boards as openDAQ devices.
 *
 * Provides no function blocks: the earlier DaqJamUsbStreaming function block
 * was replaced by this device, because the Arduino is a device and belongs in
 * openDAQ's Add Device path rather than being a transform pointed at a port.
 */
class DaqJamUsbModule final : public Module
{
public:
    explicit DaqJamUsbModule(ContextPtr ctx);

    ListPtr<IDeviceInfo> onGetAvailableDevices() override;
    DictPtr<IString, IDeviceType> onGetAvailableDeviceTypes() override;
    DevicePtr onCreateDevice(const StringPtr& connectionString,
                             const ComponentPtr& parent,
                             const PropertyObjectPtr& config) override;

private:
    /// Look up a discovered port by name so a device gets its USB identity even
    /// when the caller typed the connection string by hand.
    daqjam::SerialPortInfo describePort(const std::string& transport);

    /// Guards deviceIndex, which only exists to give each device a distinct
    /// local id when the same board is added, removed and added again.
    std::mutex sync;
    std::size_t deviceIndex{0};
};

END_NAMESPACE_DAQJAM_USB_MODULE
