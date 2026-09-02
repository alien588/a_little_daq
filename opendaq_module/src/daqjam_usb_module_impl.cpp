#include <daqjam_usb_module/daqjam_usb_module_impl.h>
#include <daqjam_usb_module/daqjam_usb_device_impl.h>
#include <daqjam_usb_module/sniffer_session.h>

#include <coretypes/version_info_factory.h>
#include <opendaq/device_info_factory.h>

#include <sstream>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

DaqJamUsbModule::DaqJamUsbModule(ContextPtr ctx)
    : Module("DaqJamUsbModule", daq::VersionInfo(0, 2, 0), std::move(ctx), "DaqJamUsbModule")
{
}

ListPtr<IDeviceInfo> DaqJamUsbModule::onGetAvailableDevices()
{
    auto devices = List<IDeviceInfo>();

    // Discovery is a USB VID/PID allowlist, not a probe. Probing would mean
    // opening every serial port and sending an INIT_REQUEST, which asserts DTR
    // and so resets any Arduino behind it, and opening a Bluetooth virtual port
    // can block for a long time. The allowlist is free and side-effect free.
    for (const auto& port : daqjam::discoverDaqJamPorts(daqjam::defaultUsbAllowlist()))
    {
        auto info = DaqJamUsbDeviceImpl::CreateDiscoveredInfo(moduleInfo, port);

        // If a sniffer is holding this port, advertise its proxy instead of the
        // port itself. Otherwise the dialog offers an entry that cannot be
        // opened -- the port is exclusive and the sniffer has it -- and the
        // obvious thing to click is the one thing that fails.
        daqjam::SnifferSession session;
        if (daqjam::findLiveSnifferSession(port.port, session))
        {
            info.setConnectionString(
                String(std::string("daqjam://") + toDaqJamTransport(session.endpoint)));
            info.setName(String(static_cast<std::string>(info.getName()) +
                                " [via USB sniffer]"));
            info.addProperty(StringProperty("SnifferEndpoint", String(session.endpoint)));
        }

        devices.pushBack(info);
    }

    return devices;
}

DictPtr<IString, IDeviceType> DaqJamUsbModule::onGetAvailableDeviceTypes()
{
    auto types = Dict<IString, IDeviceType>();
    const auto type = DaqJamUsbDeviceImpl::CreateType(moduleInfo);
    types.set(type.getId(), type);
    return types;
}

daqjam::SerialPortInfo DaqJamUsbModule::describePort(const std::string& transport)
{
    // A discovered port carries USB identity; a hand-typed connection string
    // does not. Look it up so both paths produce the same DeviceInfo, and fall
    // back to a bare record rather than refusing -- an unrecognised USB bridge
    // must never make a board unreachable.
    for (const auto& port : daqjam::enumerateSerialPorts())
    {
        if (port.port == transport)
            return port;
    }

    daqjam::SerialPortInfo bare;
    bare.port = transport;
    return bare;
}

DevicePtr DaqJamUsbModule::onCreateDevice(const StringPtr& connectionString,
                                          const ComponentPtr& parent,
                                          const PropertyObjectPtr& config)
{
    std::string transport;
    if (!parseConnectionString(static_cast<std::string>(connectionString), transport))
    {
        DAQ_THROW_EXCEPTION(InvalidParameterException,
                            "Not a DAQ Jam connection string: \"%s\". Expected "
                            "daqjam://COM6, daqjam:///dev/ttyACM0 or "
                            "daqjam://tcp:host:port",
                            connectionString.getCharPtr());
    }

    // A caller may still ask for the bare port -- typed by hand, or a
    // connection string remembered from before the sniffer was started. Honour
    // the sniffer rather than failing with "Access is denied": the intent is
    // clearly "connect to that board".
    daqjam::SnifferSession session;
    std::string snifferEndpoint;
    if (transport.rfind("tcp://", 0) != 0 &&
        daqjam::findLiveSnifferSession(transport, session))
    {
        snifferEndpoint = session.endpoint;
    }

    const auto portInfo = describePort(transport);
    if (!snifferEndpoint.empty())
        transport = snifferEndpoint;

    std::size_t index;
    {
        std::scoped_lock lock(sync);
        index = deviceIndex++;
    }

    // Prefer a serial-derived local id so the same board keeps its identity
    // across reconnects; fall back to an index when it has no serial.
    std::ostringstream localId;
    localId << "DaqJamUsb";
    if (!portInfo.usbSerial.empty())
        localId << "_" << portInfo.usbSerial;
    else
        localId << index;

    return createWithImplementation<IDevice, DaqJamUsbDeviceImpl>(
        moduleInfo,
        context,
        parent,
        String(localId.str()),
        static_cast<std::string>(connectionString),
        transport,
        portInfo,
        config);
}

END_NAMESPACE_DAQJAM_USB_MODULE
