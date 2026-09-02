/*
 * Channel for one analog input on a DAQ Jam device.
 *
 * Deliberately thin: it owns the value and domain signals and knows how to
 * apply a descriptor and publish a packet, and nothing else. The device owns
 * the serial link, the worker thread and the dump, because there is one link
 * serving the whole device rather than one per channel.
 *
 * That split is what makes the domain signal correct. The device declares an
 * exact rational sample rate and the channel turns it into a tick resolution of
 * exactly one sample period, so timestamps cannot drift -- see setDescriptors.
 */

#pragma once

#include <daqjam_usb_module/common.h>
#include <daqjam_usb_module/usb_wire.h>

#include <opendaq/channel_impl.h>
#include <opendaq/signal_config_ptr.h>

#include <cstdint>
#include <string>

BEGIN_NAMESPACE_DAQJAM_USB_MODULE

class DaqJamUsbChannelImpl final : public ChannelImpl<>
{
public:
    explicit DaqJamUsbChannelImpl(const ContextPtr& ctx,
                                  const ComponentPtr& parent,
                                  const StringPtr& localId);

    static FunctionBlockTypePtr CreateType();

    /// Build the openDAQ descriptors from the device's binary self-description.
    void setDescriptors(const daqjam::SignalConfig& config, const std::string& origin);

    /**
     * Publish one packet of samples at the given starting domain tick.
     *
     * Returns false if openDAQ refused to allocate the packet, which the device
     * surfaces as a component status rather than throwing on its worker thread.
     */
    bool publish(const daqjam::DataPacketInfo& info, std::int64_t firstTick);

    bool hasDescriptors() const
    {
        return descriptorsSet;
    }

private:
    SignalConfigPtr valueSignal;
    SignalConfigPtr domainSignal;
    bool descriptorsSet{false};
};

END_NAMESPACE_DAQJAM_USB_MODULE
