/*
 * Integration test host for the DAQ Jam USB device module.
 *
 * Loads the module into a real openDAQ Instance, checks that the device type
 * and discovery work, adds the device by connection string, and reads samples
 * back out through an ordinary openDAQ StreamReader. That last part is the
 * thing worth proving: not merely that bytes were decoded, but that the
 * DeviceInfo, channel, descriptors and domain the device publishes are
 * well-formed enough for a normal openDAQ consumer.
 *
 * Must be a C++ host rather than the Python bindings so it can be run against
 * whichever SDK the module was built for.
 *
 * Usage: module_host <module-dir> <connection-string> [expected-samples]
 *        connection string e.g. daqjam://COM6 or daqjam://tcp:127.0.0.1:9001
 */

#include <opendaq/opendaq.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace daq;

namespace
{

int failures = 0;

void pass(const std::string& what)
{
    std::printf("  PASS %s\n", what.c_str());
}

void fail(const std::string& what)
{
    ++failures;
    std::printf("  FAIL %s\n", what.c_str());
}

void check(bool condition, const std::string& what)
{
    condition ? pass(what) : fail(what);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr,
                     "usage: %s <module-dir> <connection-string> [expected-samples]\n",
                     argv[0]);
        return 2;
    }

    const std::string moduleDir = argv[1];
    const std::string connection = argv[2];
    const std::size_t wanted = argc > 3 ? std::strtoul(argv[3], nullptr, 10) : 256;

    // Whether to expect the simulator's 0..1023 ramp cannot be guessed from the
    // connection string. Routing a *real* Arduino through the USB sniffer's
    // proxy also produces a tcp: connection string, and real ADC noise is not
    // a ramp -- so the caller says which it is. "ramp" or "noramp"; omitted
    // falls back to the old guess for compatibility.
    const std::string dataArg = argc > 4 ? argv[4] : "";
    const bool expectRamp = dataArg.empty()
                                ? connection.find("tcp:") != std::string::npos
                                : dataArg == "ramp";

    std::printf("DAQ Jam device module integration test\n");
    std::printf("  module dir: %s\n", moduleDir.c_str());
    std::printf("  device:     %s\n\n", connection.c_str());

    try
    {
        const InstancePtr instance = Instance(moduleDir);

        // --- 1. the module registered its device type ---
        bool foundType = false;
        for (const auto& [id, type] : instance.getAvailableDeviceTypes())
        {
            if (id == "daqjam")
            {
                foundType = true;
                std::printf("  device type: %s -- %s (prefix \"%s\")\n",
                            type.getId().getCharPtr(),
                            type.getName().getCharPtr(),
                            type.getConnectionStringPrefix().getCharPtr());
            }
        }
        check(foundType, "module registered the daqjam device type");
        if (!foundType)
            return 1;

        // --- 2. the function block is gone ---
        bool fbStillThere = false;
        for (const auto& [id, type] : instance.getAvailableFunctionBlockTypes())
        {
            (void) type;
            if (id == "DaqJamUsbStreaming")
                fbStillThere = true;
        }
        check(!fbStillThere, "the DaqJamUsbStreaming function block is gone");

        // --- 3. discovery ---
        // Only meaningful for a real serial device; a tcp: test seam is not
        // discoverable by design, since discovery enumerates USB serial ports.
        const bool serialTarget = connection.find("tcp:") == std::string::npos;
        std::size_t discovered = 0;
        for (const auto& info : instance.getAvailableDevices())
        {
            const std::string connStr = info.getConnectionString();
            if (connStr.rfind("daqjam://", 0) != 0)
                continue;
            ++discovered;
            std::printf("  discovered: %-24s %s / %s / serial %s\n",
                        connStr.c_str(),
                        info.getManufacturer().getCharPtr(),
                        info.getModel().getCharPtr(),
                        info.getSerialNumber().getCharPtr());
        }
        if (serialTarget)
            check(discovered >= 1, "discovery found at least one DAQ Jam device");
        else
            std::printf("  (tcp target: discovery not applicable)\n");

        // --- 4. add the device ---
        const auto config =
            instance.getAvailableDeviceTypes().get("daqjam").createDefaultConfig();
        check(config.assigned(), "device type exposes a default config");
        config.setPropertyValue("AutoReconnect", False);

        const DevicePtr device = instance.addDevice(String(connection), config);
        check(device.assigned(), "device added by connection string");

        // --- 5. DeviceInfo ---
        const auto info = device.getInfo();
        check(info.assigned(), "device publishes DeviceInfo");
        if (info.assigned())
        {
            std::printf("        name         = %s\n", info.getName().getCharPtr());
            std::printf("        manufacturer = %s\n", info.getManufacturer().getCharPtr());
            std::printf("        model        = %s\n", info.getModel().getCharPtr());
            std::printf("        serial       = %s\n", info.getSerialNumber().getCharPtr());
            std::printf("        connection   = %s\n",
                        info.getConnectionString().getCharPtr());
            check(std::string(info.getConnectionString()) == connection,
                  "DeviceInfo reports the connection string it was added with");
        }

        // --- 6. structure: one channel under an AI folder, with signals ---
        const auto channels = device.getChannels();
        check(channels.getCount() == 1, "device exposes exactly one channel");

        SignalPtr valueSignal;
        if (channels.getCount() >= 1)
        {
            const auto channel = channels[0];
            std::printf("        channel      = %s\n", channel.getLocalId().getCharPtr());
            for (const auto& signal : channel.getSignals(search::Any()))
            {
                if (signal.getLocalId() == "Values")
                    valueSignal = signal;
            }
        }
        check(valueSignal.assigned(), "channel exposes a Values signal");
        if (!valueSignal.assigned())
            return 1;

        // Descriptors arrive over the wire, so allow for the handshake (and on
        // real hardware, the DTR reset and bootloader window).
        DataDescriptorPtr descriptor;
        DataDescriptorPtr domainDescriptor;
        for (int attempt = 0; attempt < 200; ++attempt)
        {
            descriptor = valueSignal.getDescriptor();
            const auto domain = valueSignal.getDomainSignal();
            if (domain.assigned())
                domainDescriptor = domain.getDescriptor();
            if (descriptor.assigned() && domainDescriptor.assigned())
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        check(descriptor.assigned(), "value descriptor arrived from the device");
        check(domainDescriptor.assigned(), "domain descriptor was synthesised");

        if (descriptor.assigned())
        {
            check(descriptor.getSampleType() == SampleType::UInt16,
                  "value sample type is UInt16, as the device declared");
            check(descriptor.getValueRange().assigned(), "value range is set");
        }

        if (domainDescriptor.assigned())
        {
            check(domainDescriptor.getSampleType() == SampleType::Int64,
                  "domain sample type is Int64");
            const auto rule = domainDescriptor.getRule();
            check(rule.assigned() && rule.getType() == DataRuleType::Linear,
                  "domain uses an implicit linear rule");
            const auto resolution = domainDescriptor.getTickResolution();
            check(resolution.assigned(), "domain tick resolution is set");
            if (resolution.assigned())
                std::printf("        tick res     = %lld/%lld s, origin %s\n",
                            static_cast<long long>(resolution.getNumerator()),
                            static_cast<long long>(resolution.getDenominator()),
                            domainDescriptor.getOrigin().getCharPtr());
        }

        // --- 7. firmware identity reached the device ---
        const std::string firmware = device.getPropertyValue("FirmwareVersion");
        const std::string fwModel = device.getPropertyValue("FirmwareModel");
        std::printf("        firmware     = %s (%s)\n", firmware.c_str(), fwModel.c_str());
        check(firmware != "unknown",
              "device learned its firmware version from DAQJAM_DEVICE_INFO");
        check(fwModel != "unknown", "device learned its model from DAQJAM_DEVICE_INFO");

        // --- 8. a normal openDAQ reader gets time-stamped samples ---
        auto reader = StreamReaderBuilder()
                          .setSignal(valueSignal)
                          .setValueReadType(SampleType::Float64)
                          .setDomainReadType(SampleType::Int64)
                          .setSkipEvents(True)
                          .build();

        std::vector<double> values(wanted);
        std::vector<std::int64_t> domain(wanted);
        std::size_t total = 0;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (total < wanted && std::chrono::steady_clock::now() < deadline)
        {
            SizeT count = wanted - total;
            reader.readWithDomain(values.data() + total, domain.data() + total, &count, 200);
            total += count;
        }

        std::printf("        read %zu of %zu requested samples\n", total, wanted);
        check(total >= wanted, "read the requested samples through a StreamReader");

        if (total >= 8)
        {
            std::printf("        first 8      = ");
            for (std::size_t i = 0; i < 8; ++i)
                std::printf("%.0f ", values[i]);
            std::printf("\n");

            bool domainOk = true;
            for (std::size_t i = 1; i < total; ++i)
            {
                if (domain[i] != domain[i - 1] + 1)
                {
                    domainOk = false;
                    std::printf("        domain breaks at %zu: %lld -> %lld\n",
                                i,
                                static_cast<long long>(domain[i - 1]),
                                static_cast<long long>(domain[i]));
                    break;
                }
            }
            check(domainOk, "domain ticks advance by exactly one per sample");

            // The simulator emits a 0..1023 ramp; real hardware does not.
            if (expectRamp)
            {
                bool rampOk = true;
                for (std::size_t i = 1; i < total; ++i)
                {
                    const double expected =
                        values[i - 1] == 1023.0 ? 0.0 : values[i - 1] + 1.0;
                    if (values[i] != expected)
                    {
                        rampOk = false;
                        break;
                    }
                }
                check(rampOk, "sample values form the unbroken 0..1023 ramp");
            }
            else
            {
                bool inRange = true;
                for (std::size_t i = 0; i < total; ++i)
                    inRange = inRange && values[i] >= 0.0 && values[i] <= 1023.0;
                check(inRange, "hardware samples are inside the 10-bit ADC range");
            }
        }

        // --- 9. teardown ---
        instance.removeDevice(device);
        pass("device removed cleanly (worker thread joined)");

        // --- 10. removal must release the transport, not merely schedule it ---
        //
        // `device` is deliberately still in scope here. openDAQ does not
        // guarantee the destructor runs at removal, so if the port were only
        // closed there, this second add would fail -- on a serial device with
        // "Access is denied", because a serial port is exclusive. That was a
        // real bug: removing and re-adding worked only if every reference
        // happened to have been dropped first.
        try
        {
            const auto readded = instance.addDevice(String(connection), config);
            check(readded.assigned(), "device can be re-added immediately after removal");

            // Verify by reading real samples, not by matching a status string.
            // After a reconnect the status is legitimately something else --
            // the device kept transmitting while no host was attached, so the
            // host correctly reports "dropped N packet(s)" -- and a liveness
            // check that depends on wording then fails for a reason that has
            // nothing to do with whether data is flowing.
            SignalPtr reSignal;
            if (readded.getChannels().getCount() >= 1)
            {
                for (const auto& signal : readded.getChannels()[0].getSignals(search::Any()))
                {
                    if (signal.getLocalId() == "Values")
                        reSignal = signal;
                }
            }
            check(reSignal.assigned(), "the re-added device exposes its Values signal");

            bool reconnected = false;
            if (reSignal.assigned())
            {
                auto reReader = StreamReaderBuilder()
                                    .setSignal(reSignal)
                                    .setValueReadType(SampleType::Float64)
                                    .setDomainReadType(SampleType::Int64)
                                    .setSkipEvents(True)
                                    .build();

                std::vector<double> v(64);
                std::vector<std::int64_t> d(64);
                std::size_t got = 0;
                const auto until =
                    std::chrono::steady_clock::now() + std::chrono::seconds(15);
                while (got < 64 && std::chrono::steady_clock::now() < until)
                {
                    SizeT count = 64 - got;
                    reReader.readWithDomain(v.data() + got, d.data() + got, &count, 200);
                    got += count;
                }
                reconnected = got >= 64;
                std::printf("        re-read %zu samples after re-adding\n", got);
            }
            check(reconnected,
                  "the re-added device streams again (transport was released on removal)");
            if (!reconnected)
                std::printf("        last status: %s\n",
                            readded.getStatusContainer()
                                .getStatusMessage("ComponentStatus")
                                .getCharPtr());

            instance.removeDevice(readded);
        }
        catch (const std::exception& exception)
        {
            fail(std::string("re-adding after removal threw: ") + exception.what());
        }
    }
    catch (const DaqException& exception)
    {
        std::printf("  FAIL openDAQ exception: %s\n", exception.what());
        ++failures;
    }
    catch (const std::exception& exception)
    {
        std::printf("  FAIL exception: %s\n", exception.what());
        ++failures;
    }

    std::printf("\n%s\n",
                failures == 0 ? "all integration checks passed"
                              : (std::to_string(failures) + " FAILURES").c_str());
    return failures == 0 ? 0 : 1;
}
