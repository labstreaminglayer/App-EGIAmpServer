#ifndef EGIAMP_AMPSERVERCONFIG_H
#define EGIAMP_AMPSERVERCONFIG_H

#include <cstdint>
#include <optional>
#include <string>
#include <stdexcept>

namespace egiamp {

struct AmpServerConfig {
    std::string serverAddress = "10.10.10.51";
    uint16_t commandPort = 9877;
    uint16_t notificationPort = 9878;
    uint16_t dataPort = 9879;
    int amplifierId = 0;
    int sampleRate = 1000;
    bool forceSampleRate = false;  // When true, reinitialize amp if running at different rate
    bool fastRecovery = false;     // When true, use native rate (no FPGA filter) for lower latency
    // Net code (0-10) to use when the amp reports one it does not recognize, e.g. a
    // previous-generation net on an adapter; -1 = none. A recognized net always wins.
    int fallbackNetCode = -1;
    bool tmsBlanking = false;      // NA500: blank the EEG for 1 ms at each BNC-in edge (BNC mode 2)
    bool spo2 = false;             // Stream SpO2 / heart rate on a separate _SpO2 LSL stream
    // Amount the Physio16 (PNS/PIB) stream is delayed to realign it with the
    // FPGA-filtered EEG in decimated mode. The PIB path leads the EEG by a fixed
    // 33 ms physical delay (measured 300 s DIN+EEG+Physio16 sweep, corroborated
    // across device versions; see scripts/delay_capture_sweep.py +
    // analyze_delay_sweep.py). The applied delay is floor(33 ms x rate) samples,
    // which the device quantizes to 8 @ 250 Hz and 16 @ 500 Hz (both 32 ms) and
    // 33 @ 1000 Hz. Applied only in decimated mode; ignored for native rates.
    int physioAlignDelayMs = 33;
    // System/pipeline latency (ms) subtracted from every pushed LSL timestamp
    // (EEG, physio, and DIN alike) to compensate for the time between
    // digitization and the sample being available to time-stamp in this client:
    // device firmware + network transmission + our read path. Measured ~5 ms via
    // scripts/audio_latency_test (native modes). Applied unconditionally, on top
    // of the decimated-only FPGA filter offset. Default intentionally slightly
    // under the measured value so we never back-date a sample *before* its event
    // (a response cannot precede its stimulus); user-tunable. Unset means the
    // per-model default, defaultSystemDelayMs() in AmpServerProtocol.h.
    std::optional<double> systemDelayMs;
    bool impedance = false;
    bool nativeFormat = false;  // When true, transmit raw int32 ADC counts instead of float microvolts
    uint16_t remotePort = 0;    // Remote control service on 127.0.0.1:<port>; 0 = off. Read at startup.

    /// Derive LSL stream name from the server address.
    /// .51 → "EGINetAmp_51", .52 → "EGINetAmp_52", localhost/127.* → "EGINetAmp_mock".
    std::string streamName() const;

    /// Suffix for LSL source ID to distinguish native/decimated mode and timestamp alignment.
    /// Ensures LSL consumers won't auto-reconnect across incompatible configurations.
    /// The caller decides `native` via usesNativeRate(), which needs the amp model
    /// (rate/mode capabilities differ between NA400 and NA500).
    std::string modeSuffix(bool native) const {
        // Decimated streams are always alignment-corrected, so "_decimated"
        // already implies aligned — no separate suffix needed.
        return native ? "_native" : "_decimated";
    }

    static AmpServerConfig loadFromFile(const std::string& filename);
    void saveToFile(const std::string& filename) const;
};

class ConfigError : public std::runtime_error {
public:
    explicit ConfigError(const std::string& message)
        : std::runtime_error(message) {}
};

} // namespace egiamp

#endif // EGIAMP_AMPSERVERCONFIG_H
