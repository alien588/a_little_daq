#include <daqjam_usb_module/daqjam_usb_channel_impl.h>

#include <opendaq/data_descriptor_factory.h>
#include <opendaq/data_rule_factory.h>
#include <opendaq/packet_factory.h>
#include <opendaq/range_factory.h>
#include <opendaq/signal_factory.h>
#include <coreobjects/unit_factory.h>
#include <coretypes/ratio_factory.h>

#include <cstring>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

namespace
{

/// Map the wire's sample type onto openDAQ's. The wire deliberately uses the
/// same numeric values, but going through a switch keeps the dependency
/// explicit rather than relying on the two enums never diverging.
SampleType toSampleType(daqjam::WireSampleType type)
{
    switch (type)
    {
        case daqjam::WireSampleType::Float32: return SampleType::Float32;
        case daqjam::WireSampleType::Float64: return SampleType::Float64;
        case daqjam::WireSampleType::UInt8: return SampleType::UInt8;
        case daqjam::WireSampleType::Int8: return SampleType::Int8;
        case daqjam::WireSampleType::UInt16: return SampleType::UInt16;
        case daqjam::WireSampleType::Int16: return SampleType::Int16;
        case daqjam::WireSampleType::UInt32: return SampleType::UInt32;
        case daqjam::WireSampleType::Int32: return SampleType::Int32;
    }
    return SampleType::UInt16;
}

}  // namespace

DaqJamUsbChannelImpl::DaqJamUsbChannelImpl(const ContextPtr& ctx,
                                           const ComponentPtr& parent,
                                           const StringPtr& localId)
    : ChannelImpl<>(CreateType(), ctx, parent, localId)
{
    valueSignal = createAndAddSignal("Values");
    domainSignal = createAndAddSignal("Time", nullptr, false);
    valueSignal.setDomainSignal(domainSignal);
}

FunctionBlockTypePtr DaqJamUsbChannelImpl::CreateType()
{
    return FunctionBlockType("DaqJamUsbChannel",
                             "DAQ Jam analog input",
                             "One analog input channel of a DAQ Jam device");
}

void DaqJamUsbChannelImpl::setDescriptors(const daqjam::SignalConfig& config,
                                          const std::string& origin)
{
    const std::string symbol = daqjam::unitSymbol(config.unitCode);

    auto valueBuilder = DataDescriptorBuilder()
                            .setSampleType(toSampleType(config.sampleType))
                            .setName(config.name.empty() ? "Values" : config.name)
                            .setValueRange(Range(config.rangeLow, config.rangeHigh));

    if (!symbol.empty())
    {
        valueBuilder.setUnit(
            Unit(String(symbol), -1, String(daqjam::unitName(config.unitCode)), nullptr));
    }

    valueSignal.setDescriptor(valueBuilder.build());

    // One tick == one sample period, expressed as the exact rational the device
    // sent. This is why SignalConfig carries num/den rather than a float: a
    // free-running Uno ADC runs at 125000/13 Hz, and any fixed tick resolution
    // (1 us, 1 ns) would have to round the sample period and let timestamps
    // drift without bound over a long acquisition.
    const auto tickResolution = Ratio(config.sampleRateDen, config.sampleRateNum);

    const auto domainDescriptor =
        DataDescriptorBuilder()
            .setSampleType(SampleType::Int64)
            .setUnit(Unit("s", -1, "seconds", "time"))
            .setTickResolution(tickResolution)
            .setRule(LinearDataRule(1, 0))
            .setOrigin(String(origin))
            .setName((config.name.empty() ? std::string("Values") : config.name) + " Time")
            .build();

    domainSignal.setDescriptor(domainDescriptor);
    descriptorsSet = true;
}

bool DaqJamUsbChannelImpl::publish(const daqjam::DataPacketInfo& info, std::int64_t firstTick)
{
    if (!descriptorsSet || info.sampleCount == 0)
        return true;  // nothing to do is not a failure

    const auto domainPacket =
        DataPacket(domainSignal.getDescriptor(), info.sampleCount, firstTick);
    const auto dataPacket =
        DataPacketWithDomain(domainPacket, valueSignal.getDescriptor(), info.sampleCount);

    if (!dataPacket.assigned())
        return false;

    std::memcpy(dataPacket.getRawData(), info.samples, info.sampleBytes);

    domainSignal.sendPacket(domainPacket);
    valueSignal.sendPacket(dataPacket);
    return true;
}

END_NAMESPACE_DAQJAM_USB_MODULE
