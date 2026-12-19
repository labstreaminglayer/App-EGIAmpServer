#include "egiamp/EGIAmpClient.h"
#include "egiamp/Endian.h"
#include "egiamp/FilterDelays.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <limits>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace egiamp {

namespace {

// Anti-alias filter (DIN->EEG) delay in seconds for the given amplifier and
// mode. The per-model, per-rate table lives in resources/sampling_rates.json
// and is compiled into egiamp/FilterDelays.h at build time (see
// cmake/generate_filter_delays.cmake). NA400's decimated values are the
// measured DIN->EEG group delay from the 300 s DIN+EEG+Physio16 sweep
// (scripts/delay_capture_sweep.py + analyze_delay_sweep.py); they differ from
// EGI's published Anti-Alias Filter Alignment values (250->112, 500->66) where
// measurement consistently shows a smaller delay. Fast-recovery and native
// rates have no FPGA filter and return 0.
double getFilterDelaySeconds(const AmplifierType type, const int sampleRate,
                             const bool fastRecovery) {
    return filterdelays::eegFilterDelayMs(type, sampleRate, fastRecovery) / 1000.0;
}

} // anonymous namespace

EGIAmpClient::EGIAmpClient() = default;

NetCode EGIAmpClient::resolveNetCode(const uint8_t reported) const {
    const auto code = static_cast<NetCode>(reported);
    const auto fallback = static_cast<NetCode>(config_.fallbackNetCode);
    if (getChannelCountFromNetCode(code) > 0 || config_.fallbackNetCode < 0 ||
        getChannelCountFromNetCode(fallback) == 0) {
        return code;
    }
    emitStatus(std::string("Net not recognized (") + netCodeName(code) + "); using the configured "
               "fallback layout, " + netCodeName(fallback) + ".\n");
    return fallback;
}

EGIAmpClient::~EGIAmpClient() {
    stopStreaming();
    disconnect();
}

void EGIAmpClient::setConfig(const AmpServerConfig& config) {
    config_ = config;
}

bool EGIAmpClient::connect() {
    if (!connection_.connect(config_.serverAddress,
                              config_.commandPort,
                              config_.notificationPort,
                              config_.dataPort)) {
        return false;
    }

    dataListening_ = false;  // Fresh data connection, not yet listening
    bncOutWidthUs_ = 0;      // New session: configure the BNC output again before triggering

    // Create notification stream — lives as long as the connection
    std::string streamName = config_.streamName();
    notificationStreamer_.createNotificationOutlet(
        streamName + "_Notifications", config_.serverAddress);

    return true;
}

void EGIAmpClient::disconnect() {
    notificationStreamer_.closeOutlet();
    connection_.disconnect();
}

bool EGIAmpClient::isConnected() const {
    return connection_.isConnected();
}

bool EGIAmpClient::isStreaming() const {
    return readerThread_ != nullptr;
}

void EGIAmpClient::emitStatus(const std::string& message) const {
    if (statusCallback_) {
        statusCallback_(message);
    }
}

void EGIAmpClient::emitError(const std::string& message) const {
    if (errorCallback_) {
        errorCallback_(message);
    }
}

void EGIAmpClient::emitChannelCount(const int count) const {
    if (channelCountCallback_) {
        channelCountCallback_(count);
    }
}

void EGIAmpClient::emitSensor(const NetCode code) const {
    if (sensorCallback_) {
        sensorCallback_(code);
    }
}

bool EGIAmpClient::commandCompleted(const std::string& response) {
    return response.find("(status complete)") != std::string::npos;
}

bool EGIAmpClient::cmd_ImpedanceAcquisitionState() {
    // Create and configure the impedance measurement handler
    impedanceMeasurement_ = std::make_unique<ImpedanceMeasurement>(connection_, config_.amplifierId);

    impedanceMeasurement_->setStatusCallback([this](const std::string& msg) {
        emitStatus(msg);
    });

    impedanceMeasurement_->setSampleRate(config_.sampleRate);
    impedanceMeasurement_->setScalingFactor(details_.scalingFactor);
    impedanceMeasurement_->setNA500(details_.amplifierType == AmplifierType::NA500);
    impedanceMeasurement_->setSpo2Enabled(config_.spo2);
    if (details_.amplifierType == AmplifierType::NA500) {
        // Net Station's ideal signal; the NA500's drive measures 5036 uV p-p on
        // every channel, while self-calibration catches a switching transient.
        impedanceMeasurement_->setIdealSignal(5000.0f);
    }
    impedanceMeasurement_->setNetSize(getChannelCountFromNetCode(details_.netCode));

    // Set up the amplifier in impedance measurement state
    if (!impedanceMeasurement_->setupImpedanceState()) {
        throw std::runtime_error("Failed to configure impedance state");
    }

    return true;
}

bool EGIAmpClient::queryAmplifierDetails() {
    try {
        std::string response;
        for (int attempt = 0; attempt < 3; attempt++) {
            response = connection_.sendCommand(
                "cmd_GetAmpDetails", config_.amplifierId, 0, "0");
            if (response.find("amp_details") != std::string::npos) {
                break;
            }
            // Occasionally (observed on the NA500) the response comes back
            // without the amp_details payload; retry rather than proceeding
            // with an Unknown amplifier type, which would cascade into wrong
            // packet-format and initialization decisions.
            emitStatus("Amplifier details incomplete (attempt " +
                       std::to_string(attempt + 1) + "/3): " + response + "\n");
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        emitStatus("__________________________\n  Amplifier Details\n__________________________\n");

        std::regex token(R"(\((\w+)\s+([^()]+)\))");
        std::smatch match;

        while (std::regex_search(response, match, token)) {
            std::string key = match[1].str();
            std::string value = match[2].str();

            if (key.find("packet_format") != std::string::npos) {
                details_.packetType = static_cast<PacketType>(std::stoi(value));
                emitStatus("    Packet Format: " + value + "\n");

            } else if (key.find("number_of_channels") != std::string::npos) {
                details_.channelCount = std::stoi(value);
                emitStatus("    Channel Count: " + value + "\n");

            } else if (key.find("amp_type") != std::string::npos) {
                if (value.find("NA300") != std::string::npos) {
                    details_.amplifierType = AmplifierType::NA300;
                } else if (value.find("NA400") != std::string::npos) {
                    details_.amplifierType = AmplifierType::NA400;
                } else if (value.find("NA500") != std::string::npos) {
                    details_.amplifierType = AmplifierType::NA500;
                }

            } else if (key.find("legacy_board") != std::string::npos) {
                // NA410 is differentiated from NA400 by legacy_board
                if (value.find("true") != std::string::npos &&
                    details_.amplifierType == AmplifierType::Unknown) {
                    details_.amplifierType = AmplifierType::NA410;
                }

            } else if (key.find("serial_number") != std::string::npos) {
                details_.serialNumber = value;
                emitStatus("    Serial Number: " + value + "\n");

            } else if (key.find("system_version") != std::string::npos) {
                details_.firmwareVersion = value;
                emitStatus("    Firmware Version: " + value + "\n");
            }

            response = match.suffix().str();
        }

        emitStatus(std::string("    Amplifier Type: ") + amplifierTypeName(details_.amplifierType) + "\n");
        emitStatus("__________________________\n__________________________\n");

        details_.scalingFactor = getScalingFactor(details_.amplifierType);
        if (details_.scalingFactor == 1.0f) {
            emitStatus("Warning: no calibrated microvolt scaling factor for this "
                       "amplifier model; float output will be raw ADC counts.\n");
        }

        return true;
    } catch (...) {
        return false;
    }
}

void EGIAmpClient::ensureListening() {
    // Send cmd_ListenToAmp at most once per data connection. The NA500 keeps
    // one persistent listening connection for the whole session because its
    // AmpServer wedges data delivery once a listener is dropped (no new
    // listener receives data until the amp is restarted) and
    // cmd_StopListeningToAmp wedges the client session outright.
    if (!dataListening_) {
        connection_.sendDatastreamCommand("cmd_ListenToAmp", config_.amplifierId, 0, "0");
        dataListening_ = true;
    }
}

bool EGIAmpClient::isAmplifierStreaming() {
    // Try to receive data with a short timeout to detect if amp is already running.
    if (details_.amplifierType == AmplifierType::NA500) {
        // NA500: probe on the persistent listening connection and leave it
        // open — never StopListening or reconnect (see ensureListening()).
        // The consumed packet is negligible; the reader tolerates starting
        // mid-stream.
        try {
            ensureListening();
            auto& stream = connection_.dataStream();
            stream.clear();
            connection_.setDataStreamTimeout(std::chrono::seconds(2));

            AmpDataPacketHeader header{};
            stream.read(reinterpret_cast<char*>(&header), sizeof(header));
            if (!stream.good()) {
                stream.clear();
                return false;
            }
            // Consume the payload so the stream stays packet-aligned
            const uint64_t length = big_to_native(header.length);
            if (length == 0 || length > (10u << 20)) {
                // Implausible length — treat as a corrupt/misaligned stream
                stream.clear();
                return false;
            }
            std::vector<char> payload(length);
            stream.read(payload.data(), static_cast<std::streamsize>(length));
            const bool ok = stream.good();
            stream.clear();
            return ok;
        } catch (...) {
            try { connection_.dataStream().clear(); } catch (...) {}
            return false;
        }
    }

    // NA400 and others: probe, then reconnect the data stream to reset the
    // buffer position.
    try {
        connection_.sendDatastreamCommand("cmd_ListenToAmp", config_.amplifierId, 0, "0");

        auto& stream = connection_.dataStream();
        stream.clear();
        connection_.setDataStreamTimeout(std::chrono::seconds(2));

        // Try to read a packet header
        AmpDataPacketHeader header{};
        stream.read(reinterpret_cast<char*>(&header), sizeof(header));

        const bool wasStreaming = stream.good();

        // Stop listening and reconnect the data stream to clear any buffered data
        connection_.sendDatastreamCommand("cmd_StopListeningToAmp", config_.amplifierId, 0, "0");
        connection_.reconnectDataStream();
        dataListening_ = false;

        return wasStreaming;
    } catch (...) {
        // Timeout or error - amp is not streaming
        try {
            connection_.sendDatastreamCommand("cmd_StopListeningToAmp", config_.amplifierId, 0, "0");
            connection_.reconnectDataStream();
            dataListening_ = false;
        } catch (...) {}
        return false;
    }
}

int EGIAmpClient::detectSampleRate() {
    // Read packets and calculate sample rate from unique packetCounter values.
    // At lower sample rates the NA400 sends duplicate packets (same
    // packetCounter), so we count unique samples, not total packets received.
    // Also detects the sensor net code from the first packet.
    // NA500: measures on the persistent listening connection and leaves it
    // open (see ensureListening()); others listen/stop/reconnect around the
    // measurement.
    const bool persistent = details_.amplifierType == AmplifierType::NA500;
    try {
        if (persistent) {
            ensureListening();
        } else {
            connection_.sendDatastreamCommand("cmd_ListenToAmp", config_.amplifierId, 0, "0");
        }

        auto& stream = connection_.dataStream();
        stream.clear();
        connection_.setDataStreamTimeout(std::chrono::seconds(3));

        uint64_t firstTimestamp = 0;
        uint64_t lastTimestamp = 0;
        uint64_t lastPacketCounter = 0;
        int uniqueSampleCount = 0;
        bool netCodeCaptured = false;
        // Cap by packet count AND measured duration: the NA400 delivers ~1000
        // packets/s at every rate (duplicates below 1000 Hz), but the NA500
        // sends no duplicates, so at 250 Hz 1000 chunked packets would take
        // ~30 s. ~1.2 s of amp-timestamped data is plenty for rate detection.
        constexpr int packetsToRead = 1000;
        constexpr uint64_t maxSpanUs = 1200000;

        for (int i = 0; i < packetsToRead && stream.good(); i++) {
            if (firstTimestamp != 0 && lastTimestamp > firstTimestamp &&
                lastTimestamp - firstTimestamp >= maxSpanUs) {
                break;
            }
            AmpDataPacketHeader header{};
            stream.read(reinterpret_cast<char*>(&header), sizeof(header));
            header.ampID = big_to_native(header.ampID);
            header.length = big_to_native(header.length);

            const int nSamples = header.length / sizeof(PacketFormat2);
            for (int s = 0; s < nSamples && stream.good(); s++) {
                PacketFormat2 packet{};
                stream.read(reinterpret_cast<char*>(&packet), sizeof(packet));

                // Capture net code from the first packet
                if (!netCodeCaptured) {
                    detectedNetCode_ = resolveNetCode(packet.netCode);
                    netCodeCaptured = true;
                }

                // Only count unique samples (different packetCounter)
                if (packet.packetCounter != lastPacketCounter) {
                    if (firstTimestamp == 0) {
                        firstTimestamp = packet.timeStamp;
                    } else if (packet.timeStamp > lastTimestamp + 1000000 ||
                               packet.timeStamp < lastTimestamp) {
                        // Timestamp discontinuity: stale pre-restart samples
                        // buffered on the connection followed by fresh data
                        // (common on the NA500's persistent connection).
                        // Restart the measurement from here.
                        firstTimestamp = packet.timeStamp;
                        uniqueSampleCount = 0;
                    }
                    lastTimestamp = packet.timeStamp;
                    lastPacketCounter = packet.packetCounter;
                    uniqueSampleCount++;
                }
            }
        }

        if (!persistent) {
            connection_.sendDatastreamCommand("cmd_StopListeningToAmp", config_.amplifierId, 0, "0");
            connection_.reconnectDataStream();
            dataListening_ = false;
        } else {
            stream.clear();
        }

        if (uniqueSampleCount > 1 && lastTimestamp > firstTimestamp) {
            // timeStamp is in microseconds
            const auto durationUs = static_cast<double>(lastTimestamp - firstTimestamp);
            const double durationSec = durationUs / 1000000.0;
            const double rate = (uniqueSampleCount - 1) / durationSec;

            // Snap to the nearest standard rate. Includes the high native
            // rates so an externally-configured NA400 (up to 8000) or NA500
            // (up to 16000) is detected correctly.
            if (rate < 375) return 250;
            if (rate < 750) return 500;
            if (rate < 1500) return 1000;
            if (rate < 3000) return 2000;
            if (rate < 6000) return 4000;
            if (rate < 12000) return 8000;
            return 16000;
        }

        return 0;  // Detection failed
    } catch (...) {
        try {
            if (!persistent) {
                connection_.sendDatastreamCommand("cmd_StopListeningToAmp", config_.amplifierId, 0, "0");
                connection_.reconnectDataStream();
                dataListening_ = false;
            } else {
                connection_.dataStream().clear();
            }
        } catch (...) {}
        return 0;
    }
}

bool EGIAmpClient::queryAmpState() {
    // Query if amp is running and detect its sample rate and sensor.
    // Amplifier details first: the probes below behave differently per model
    // (the NA500 needs the persistent-listener variants).
    if (details_.amplifierType == AmplifierType::Unknown) {
        queryAmplifierDetails();
    }
    ampWasRunning_ = isAmplifierStreaming();

    if (ampWasRunning_) {
        detectedSampleRate_ = detectSampleRate();
        emitStatus("Detected sample rate: " + std::to_string(detectedSampleRate_) + " Hz\n");
        emitStatus(std::string("Detected sensor: ") + netCodeName(detectedNetCode_) + "\n");
    } else {
        detectedSampleRate_ = 0;
        detectedNetCode_ = NetCode::Unknown;
    }

    return ampWasRunning_;
}

bool EGIAmpClient::waitForAmpPowerOn(const int timeoutSeconds) {
    // Read the notification stream until ntn_AmpPowerOn arrives (requires an
    // active cmd_ReceiveNotifications subscription). Safe to call from the
    // main thread during startup (notification thread not yet running) and
    // from the notification thread during proactive recovery (same thread
    // that normally reads this stream).
    try {
        auto& notifStream = connection_.notificationStream();
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(timeoutSeconds);
        while (std::chrono::steady_clock::now() < deadline && !stopFlag_) {
            notifStream.clear();
            connection_.setNotificationStreamTimeout(std::chrono::milliseconds(500));
            char notifBuffer[4096];
            notifStream.getline(notifBuffer, sizeof(notifBuffer));
            if (!notifStream.good()) {
                continue;  // Timeout, retry
            }
            if (std::string(notifBuffer).find("ntn_AmpPowerOn") != std::string::npos) {
                return true;
            }
        }
    } catch (...) {}
    return false;
}

bool EGIAmpClient::initAmplifier() {
    emitStatus("Initializing Amplifier...\n");

    const int ampId = config_.amplifierId;
    const std::string sampleRate = std::to_string(config_.sampleRate);

    // Stop and power off first to reset state
    connection_.sendCommand("cmd_Stop", ampId, 0, "0");
    connection_.sendCommand("cmd_SetPower", ampId, 0, "0");

    // The NA500 silently drops configuration and start commands issued while
    // it is still powering up (which can take ~10 s from cold), so power it on
    // first and wait for ntn_AmpPowerOn before configuring. The NA400 path is
    // left untouched: it tolerates the immediate sequence, and waiting here
    // would add an unverified dependency on its notification timing.
    if (details_.amplifierType == AmplifierType::NA500) {
        connection_.sendCommand("cmd_ReceiveNotifications", ampId, 0, "0");
        // The NA500 stamps packets with its own clock, which nothing else keeps
        // in sync; set it to UTC epoch us at power-on, as Net Station does.
        const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        connection_.sendCommand("cmd_SetAmpTime", ampId, 0, std::to_string(nowUs));
        connection_.sendCommand("cmd_SetPower", ampId, 0, "1");
        emitStatus("Waiting for amplifier power-on...\n");
        if (waitForAmpPowerOn(30)) {
            emitStatus("Amplifier powered on.\n");
        } else {
            emitStatus("Warning: no power-on confirmation within 30 s, continuing.\n");
        }
        // Front-end switch commands sent within ~20 ms of power-on are silently
        // lost (measured), which leaves the EEG at full scale. Let it settle.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    // Set sample rate. Native rates have no FPGA anti-alias filter (lower
    // latency); decimated rates do. The rate ranges for each mode depend on
    // the amplifier model — see usesNativeRate() in AmpServerProtocol.h.
    const bool useNative = usesNativeRate(details_.amplifierType,
                                          config_.sampleRate, config_.fastRecovery);

    if (config_.fastRecovery && !useNative) {
        emitStatus("Warning: Fast recovery not available at " +
                   std::to_string(config_.sampleRate) + " Hz, using decimated mode.\n");
    }

    if (useNative) {
        connection_.sendCommand("cmd_SetNativeRate", ampId, 0, sampleRate);
        emitStatus("Using native rate (fast recovery, no FPGA filter).\n");
    } else {
        connection_.sendCommand("cmd_SetDecimatedRate", ampId, 0, sampleRate);
        emitStatus("Using decimated rate (FPGA anti-alias filter enabled).\n");
    }

    // Power on (NA500 was already powered on above, before configuration)
    if (details_.amplifierType != AmplifierType::NA500) {
        connection_.sendCommand("cmd_SetPower", ampId, 0, "1");
    }

    // NA500 front end, physio gains and triggers (impedance mode then overrides
    // the front end); no-op on other models.
    enableNA500FrontEnd();

    // Configure acquisition state (impedance or default)
    if (config_.impedance) {
        try {
            cmd_ImpedanceAcquisitionState();
        } catch (const std::exception& ex) {
            emitError(std::string("Failed to configure impedance mode: ") + ex.what());
            return false;
        }
    } else {
        // Set default acquisition state when not in impedance mode
        connection_.sendCommand("cmd_DefaultAcquisitionState", ampId, 0, "0");
    }

    // Start
    connection_.sendCommand("cmd_Start", ampId, 0, "0");

    return true;
}

void EGIAmpClient::enableNA500FrontEnd() {
    // The NA500's EEG sits at negative full scale until its buffered reference
    // is switched on, and every cmd_Stop switches it off again.
    if (details_.amplifierType == AmplifierType::NA500) {
        connection_.sendCommand("cmd_SetBufferedReference", config_.amplifierId, 0, "1");
        // Without this the DB9 inputs read 0, i.e. all 16 active (they are active-low).
        connection_.sendCommand("cmd_SetDinEnable", config_.amplifierId, 0, "1");
        // Quiet mode turns the front light off while recording, like Net Station's option.
        connection_.sendCommand("cmd_SetQuietMode", config_.amplifierId, 0, "1");
        configureNA500BncInput();
        configureNA500Spo2();
        // Physio gains persist on the amp across sessions; pin them to 12, the
        // power-on default, which the physio scaling assumes (same as the EEG's).
        for (int ch = 0; ch < 16; ch++) {
            connection_.sendCommand("cmd_SetPIBChannelGain", config_.amplifierId, ch, "12");
        }
    }
}

void EGIAmpClient::configureNA500BncInput() {
    if (details_.amplifierType != AmplifierType::NA500) return;

    // Mode 1 reports each rising edge as DIN bit 16. Mode 2 also blanks the EEG
    // and needs a width (100-1600 us) first; it stays armed for later pulses.
    // Apply on stream setup, including when joining an already-running amp,
    // and again after reinitialization.
    if (!config_.tmsBlanking) {
        if (!commandCompleted(connection_.sendCommand("cmd_SetBncInMode",
                config_.amplifierId, 0, "1"))) {
            throw std::runtime_error("Failed to enable BNC input events");
        }
        emitStatus("BNC input: input events, TMS blanking off.\n");
        return;
    }
    constexpr int blankingWidthUs = 1000;
    if (!commandCompleted(connection_.sendCommand("cmd_SetBlankingPulseWidth",
            config_.amplifierId, 0, std::to_string(blankingWidthUs)))) {
        throw std::runtime_error("Failed to set BNC input blanking pulse width");
    }
    if (!commandCompleted(connection_.sendCommand("cmd_SetBncInMode",
            config_.amplifierId, 0, "2"))) {
        throw std::runtime_error("Failed to enable BNC input TMS blanking");
    }
    emitStatus("BNC input: TMS blanking enabled (1000 us), with input events.\n");
}

void EGIAmpClient::configureNA500Spo2() {
    if (details_.amplifierType != AmplifierType::NA500 || !config_.spo2) return;
    if (!commandCompleted(connection_.sendCommand("cmd_SetSpo2Enable",
            config_.amplifierId, 0, "1"))) {
        throw std::runtime_error("Failed to enable SpO2 input");
    }
    emitStatus("SpO2 input enabled (NA500).\n");
}

void EGIAmpClient::haltAmplifier() {
    emitStatus("Stopping stream...\n");

    // Stop impedance measurement if running
    if (impedanceMeasurement_) {
        impedanceMeasurement_->stop();
        if (weInitializedAmp_) {
            // Reset amplifier to default state
            impedanceMeasurement_->resetToDefaultState();
        }
        impedanceMeasurement_.reset();
    }
    impedanceModeActive_ = false;

    try {
        // NA500: cmd_StopListeningToAmp wedges data delivery for the whole
        // client session (and possibly beyond) — never send it; disconnecting
        // the socket is sufficient cleanup.
        if (details_.amplifierType != AmplifierType::NA500) {
            connection_.sendDatastreamCommand("cmd_StopListeningToAmp",
                                              config_.amplifierId, 0, "0");
        }
        if (weInitializedAmp_) {
            // Only stop/power off if we initialized the amp ourselves
            connection_.sendCommand("cmd_Stop", config_.amplifierId, 0, "0");
            connection_.sendCommand("cmd_SetPower", config_.amplifierId, 0, "0");
            emitStatus("Amplifier stopped.\n");
        }
        emitStatus("Stream Stopped.\n");
    } catch (...) {}

    // Close the LSL outlets so next session starts fresh
    streamer_.closeOutlet();
    dinStreamer_.closeOutlet();
    spo2Streamer_.closeOutlet();
    impedanceStreamer_.closeOutlet();
    lastDINValue_ = 0xFFFF;  // DINs are active-low; 0xFFFF = idle (no inputs)
    lastEventBits_ = 0x03;  // photocell and audio idle high
    hasLastSpO2_ = false;
    lastSpO2Status_ = 0;
    lastSpO2Value_ = 0;
    lastSpO2HeartRate_ = 0;
    samplesSinceLastSpO2Push_ = 0;
    streamLost_ = false;
    ampRestarted_ = false;
    recoveryAttempts_ = 0;
}

bool EGIAmpClient::startStreaming() {
    if (isStreaming()) {
        return false;
    }

    stopFlag_ = false;

    // Everything below talks to the AmpServer; sendCommand() throws when the
    // server stops responding (seen on the NA500 after firmware crashes).
    // Convert that into a clean failure instead of letting the exception
    // escape into the caller (e.g. a Qt slot).
    try {

    if (!queryAmplifierDetails()) {
        emitError("Failed to get amplifier details");
        return false;
    }

    // Reject unsupported rate/mode combinations before touching the amp.
    // The GUI offers the union of all models' rates; which are valid is only
    // knowable now that the amplifier has identified itself.
    if (!supportsSampleRate(details_.amplifierType, config_.sampleRate,
                            config_.fastRecovery)) {
        const bool native = usesNativeRate(details_.amplifierType,
                                           config_.sampleRate, config_.fastRecovery);
        emitError(std::string(amplifierTypeName(details_.amplifierType)) +
                  " does not support " + std::to_string(config_.sampleRate) +
                  " Hz in " + (native ? "native (low latency)" : "decimated") +
                  " mode. Please select a different sample rate.");
        return false;
    }

    // Check if amplifier is already streaming data

    if (bool ampRunning = isAmplifierStreaming()) {
        // Detect the current sample rate
        const int detectedRate = detectSampleRate();

        // Determine if we need to reinitialize
        bool needsReinit = false;
        if (config_.forceSampleRate && detectedRate > 0) {
            if (detectedRate != config_.sampleRate) {
                // Rate mismatch - must reinitialize
                needsReinit = true;
            } else if (!config_.fastRecovery &&
                       config_.sampleRate >= minNativeRate(details_.amplifierType) &&
                       config_.sampleRate <= maxDecimatedRate(details_.amplifierType)) {
                // Rate matches, but at rates where this amp supports both modes
                // (NA400: 500/1000; NA500: 250-2000) the stream doesn't reveal
                // native vs decimated, and the user configured decimated. Reinit
                // to guarantee decimated mode so the alignment we apply is correct.
                needsReinit = true;
                emitStatus("Reinitializing to ensure decimated mode for alignment.\n");
            }
        }

        // Impedance mode requires specific amplifier configuration
        if (config_.impedance) {
            needsReinit = true;
            emitStatus("Impedance mode requested, reinitializing amplifier...\n");
        }

        if (needsReinit) {
            emitStatus("Amplifier running at " + std::to_string(detectedRate) +
                       " Hz, reinitializing for " + std::to_string(config_.sampleRate) + " Hz...\n");
            // Stop, change rate, restart (no power cycle)
            connection_.sendCommand("cmd_Stop", config_.amplifierId, 0, "0");
            const std::string rateStr = std::to_string(config_.sampleRate);
            const bool useNative = usesNativeRate(details_.amplifierType,
                                                  config_.sampleRate, config_.fastRecovery);
            if (useNative) {
                connection_.sendCommand("cmd_SetNativeRate", config_.amplifierId, 0, rateStr);
                emitStatus("Using native rate (fast recovery, no FPGA filter).\n");
            } else {
                connection_.sendCommand("cmd_SetDecimatedRate", config_.amplifierId, 0, rateStr);
                emitStatus("Using decimated rate (FPGA anti-alias filter enabled).\n");
            }

            enableNA500FrontEnd();  // no-op on other models

            // Configure impedance state if requested
            if (config_.impedance) {
                try {
                    cmd_ImpedanceAcquisitionState();
                } catch (const std::exception& ex) {
                    emitError(std::string("Failed to configure impedance mode: ") + ex.what());
                    return false;
                }
            }

            connection_.sendCommand("cmd_Start", config_.amplifierId, 0, "0");
            weInitializedAmp_ = true;
        } else {
            emitStatus("Amplifier is already running, skipping initialization.\n");
            weInitializedAmp_ = false;
            configureNA500BncInput();
        configureNA500Spo2();

            // Use detected sample rate if available
            if (detectedRate > 0) {
                config_.sampleRate = detectedRate;
                emitStatus("Using detected sample rate: " + std::to_string(detectedRate) + " Hz\n");
            }

            // At rates where the amp supports both modes (NA400: 500/1000;
            // NA500: 250-2000), native and decimated are indistinguishable in
            // the data stream. Warn the user but trust their configuration.
            if (config_.sampleRate >= minNativeRate(details_.amplifierType) &&
                config_.sampleRate <= maxDecimatedRate(details_.amplifierType)) {
                const bool weUseNative = config_.fastRecovery;
                emitStatus("Warning: Cannot verify whether the amplifier is running in native or "
                           "decimated mode at " + std::to_string(config_.sampleRate) +
                           " Hz. Assuming " +
                           std::string(weUseNative ? "native" : "decimated") +
                           " mode as configured.\n");
            }
        }
    } else {
        emitStatus("Amplifier is not running, initializing...\n");
        initAmplifier();
        weInitializedAmp_ = true;
    }

    // Start listening for data (no-op on the NA500 if the persistent
    // connection is already listening from the probes above)
    ensureListening();

    if (details_.channelCount != 0) {
        emitChannelCount(details_.channelCount);
    }

    // Subscribe to notifications
    connection_.sendCommand("cmd_ReceiveNotifications", config_.amplifierId, 0, "0");

    // Query Physio16 connection status
    connection_.sendCommand("cmd_GetPhysioConnectionStatus", config_.amplifierId, 0, "0");

    // Read notifications until we find physio status or timeout.
    // During cold start, several notifications may precede the physio response
    // (client_connected, ntn_AmpPowerOff, ntn_AmpPowerOn, ntn_AmpStarted, etc.)
    // and some arrive with delay as the amplifier initializes hardware.
    physioConnectionStatus_ = 0;
    try {
        auto& notifStream = connection_.notificationStream();
        const std::regex statusRegex(R"(ntn_PhysioConnectionStatus\s+\d+\s+\d+\s+\+(\d+))");

        // The NA500 never sends ntn_PhysioConnectionStatus, and leaving its data
        // port unread for these 5 s makes it silently drop ~4 s of samples.
        const int attempts = details_.amplifierType == AmplifierType::NA500 ? 0 : 10;
        for (int attempt = 0; attempt < attempts; attempt++) {
            notifStream.clear();  // Reset stream state after any prior timeout
            connection_.setNotificationStreamTimeout(std::chrono::milliseconds(500));
            char notifBuffer[4096];
            notifStream.getline(notifBuffer, sizeof(notifBuffer));

            if (!notifStream.good()) {
                continue;  // Timeout or read error, retry
            }

            std::string notification(notifBuffer);
            if (std::smatch match; std::regex_search(notification, match, statusRegex)) {
                physioConnectionStatus_ = std::stoi(match[1].str());
                emitStatus("Physio16 connection status: " + std::to_string(physioConnectionStatus_) +
                           " (" + (physioConnectionStatus_ == 0 ? "none" :
                                   physioConnectionStatus_ == 1 ? "port 1 - 16 channels" :
                                   physioConnectionStatus_ == 2 ? "port 2 - 16 channels" :
                                   "both ports - 32 channels") + ")\n");
                break;
            }
            // Not the physio notification, try again
        }

        if (details_.amplifierType == AmplifierType::NA500) {
            // The NA500 never reports a Physio16; its 16 physio inputs are always
            // in the data stream, so always stream them.
            physioConnectionStatus_ = 1;
            emitStatus("Physio16: streaming the NA500's 16 physio channels\n");
        } else if (physioConnectionStatus_ == 0) {
            emitStatus("Physio16: no device detected\n");
        }
    } catch (...) {
        emitStatus("Physio16: query timed out, assuming no device\n");
        physioConnectionStatus_ = 0;
    }

    // Start notification thread
    notificationThread_ = std::make_unique<std::thread>([this]() {
        try {
            processNotifications();
        } catch (...) {}
    });

    // Start reader thread
    readerThread_ = std::make_unique<std::thread>([this]() {
        emitStatus("Amplifier initialized.\n");
        try {
            if (details_.packetType == PacketType::Format1) {
                readPacketFormat1();
            } else {
                readPacketFormat2();
            }
        } catch (const std::exception& ex) {
            emitError(std::string("Error while reading data stream: ") + ex.what());
        }
        haltAmplifier();
    });

    return true;

    } catch (const std::exception& ex) {
        emitError(std::string("Failed to start streaming: ") + ex.what());
        return false;
    } catch (...) {
        emitError("Failed to start streaming: unknown error");
        return false;
    }
}

void EGIAmpClient::stopStreaming() {
    stopFlag_ = true;
    recoveryCv_.notify_all();  // Wake reader thread if blocked on recovery

    if (readerThread_) {
        readerThread_->join();
        readerThread_.reset();
    }

    if (notificationThread_) {
        notificationThread_->join();
        notificationThread_.reset();
    }
}

bool EGIAmpClient::startImpedanceMode() {
    if (!isStreaming()) {
        emitError("Cannot start impedance mode: not streaming");
        return false;
    }

    if (impedanceModeActive_) {
        return true;  // Already active
    }

    emitStatus("Starting impedance mode...\n");

    // Create and configure impedance measurement handler
    impedanceMeasurement_ = std::make_unique<ImpedanceMeasurement>(connection_, config_.amplifierId);
    impedanceMeasurement_->setStatusCallback([this](const std::string& msg) {
        emitStatus(msg);
    });
    impedanceMeasurement_->setSampleRate(config_.sampleRate);
    impedanceMeasurement_->setScalingFactor(details_.scalingFactor);
    impedanceMeasurement_->setNA500(details_.amplifierType == AmplifierType::NA500);
    impedanceMeasurement_->setSpo2Enabled(config_.spo2);
    if (details_.amplifierType == AmplifierType::NA500) {
        // Net Station's ideal signal; the NA500's drive measures 5036 uV p-p on
        // every channel, while self-calibration catches a switching transient.
        impedanceMeasurement_->setIdealSignal(5000.0f);
    }
    impedanceMeasurement_->setNetSize(getChannelCountFromNetCode(details_.netCode));

    // Set up the amplifier in impedance measurement state
    if (!impedanceMeasurement_->setupImpedanceState()) {
        emitError("Failed to configure impedance state");
        impedanceMeasurement_.reset();
        return false;
    }

    // Create impedance LSL outlet
    int nChannels = getChannelCountFromNetCode(details_.netCode);
    if (nChannels <= 0) {
        nChannels = details_.channelCount;
    }
    const std::string streamName = config_.streamName() + "_Impedance";
    impedanceStreamer_.createImpedanceOutlet(streamName, nChannels, config_.serverAddress, details_);
    emitStatus("Impedance stream created.\n");

    // Configure channel count and start scanning
    impedanceMeasurement_->setChannelCount(nChannels);
    impedanceMeasurement_->startContinuousScan(impedanceStreamer_);
    emitStatus("Impedance scanning started.\n");

    impedanceModeActive_ = true;
    return true;
}

void EGIAmpClient::stopImpedanceMode() {
    if (!impedanceModeActive_) {
        return;  // Already stopped
    }

    emitStatus("Stopping impedance mode...\n");

    // Stop scanning and reset amplifier state
    if (impedanceMeasurement_) {
        impedanceMeasurement_->stop();
        impedanceMeasurement_->resetToDefaultState();
        impedanceMeasurement_.reset();
    }

    // Close impedance outlet
    impedanceStreamer_.closeOutlet();
    emitStatus("Impedance stream closed.\n");

    impedanceModeActive_ = false;
    emitStatus("Impedance mode stopped.\n");
}

bool EGIAmpClient::isImpedanceModeActive() const {
    return impedanceModeActive_;
}

bool EGIAmpClient::triggerBncOut(const int widthUs) {
    if (!isStreaming() || details_.amplifierType != AmplifierType::NA500) {
        emitError("BNC output trigger needs a streaming Net Amps 500");
        return false;
    }
    try {
        // Mode and width only once per session (or width change), so a trigger
        // normally costs a single command round trip.
        if (bncOutWidthUs_ != widthUs) {
            if (bncOutWidthUs_ == 0) {
                connection_.sendCommand("cmd_SetBncOutMode", config_.amplifierId, 0, "1");  // manual
            }
            connection_.sendCommand("cmd_SetBncOutPulseWidth", config_.amplifierId, 0,
                                    std::to_string(widthUs));
            bncOutWidthUs_ = widthUs;
        }
        return commandCompleted(
            connection_.sendCommand("cmd_SetTriggerBncManualOut", config_.amplifierId, 0, "0"));
    } catch (const std::exception& ex) {
        emitError(std::string("BNC output trigger failed: ") + ex.what());
        return false;
    }
}

bool EGIAmpClient::shutdownAmpServer() {
    try {
        emitStatus("Sending shutdown command to Amp Server...\n");
        connection_.sendCommand("cmd_Exit", 0, 0, "0");
        emitStatus("Amp Server shutdown command sent.\n");
        return true;
    } catch (const std::exception& ex) {
        emitError(std::string("Failed to send shutdown command: ") + ex.what());
        return false;
    } catch (...) {
        emitError("Failed to send shutdown command: unknown error");
        return false;
    }
}

void EGIAmpClient::run() {
    if (!connect()) {
        emitError("Could not connect to AmpServer. Please check network settings.");
        return;
    }

    if (!startStreaming()) {
        emitError("Failed to start streaming");
        disconnect();
        return;
    }

    // Wait for reader thread to finish
    if (readerThread_) {
        readerThread_->join();
        readerThread_.reset();
    }

    if (notificationThread_) {
        notificationThread_->join();
        notificationThread_.reset();
    }

    disconnect();
}

void EGIAmpClient::processNotifications() {
    auto& stream = connection_.notificationStream();
    bool ampStopped = false;
    bool pendingRecovery = false;  // Set when stop+poweroff sequence detected
    int streamLostPollTicks = 0;   // NA500 passive-recovery poll counter

    while (!stopFlag_) {
        // If stop+poweroff was detected and reader has noticed stream loss,
        // proactively reinitialize the amp with our original settings
        if (pendingRecovery && streamLost_) {
            pendingRecovery = false;
            ampStopped = false;
            attemptRecovery(true);
            continue;
        }

        // The NA500 emits no ntn_AmpStarted, so a restart by an external app
        // (without a power cycle) produces no notification we can react to.
        // While the stream is lost, poll the data port every few seconds and
        // run passive recovery once data is flowing again. (The reader thread
        // is blocked on recoveryCv_ whenever streamLost_ is set, so touching
        // the data stream here is safe.)
        if (streamLost_ && !pendingRecovery &&
            details_.amplifierType == AmplifierType::NA500) {
            if (++streamLostPollTicks >= 5) {
                streamLostPollTicks = 0;
                if (isAmplifierStreaming()) {
                    emitStatus("Data detected on amp restart (no notification); "
                               "attempting passive recovery.\n");
                    ampStopped = false;
                    attemptRecovery(false);
                    continue;
                }
            }
        } else {
            streamLostPollTicks = 0;
        }

        stream.clear();  // Reset stream state after any prior timeout
        connection_.setNotificationStreamTimeout(std::chrono::seconds(1));
        char response[4096];
        stream.getline(response, sizeof(response));

        if (!stream.good()) {
            continue;  // Timeout, retry
        }

        std::string notification(response);
        if (!notification.empty()) {
            // Push to LSL notification stream
            notificationStreamer_.pushNotification(notification, lsl::local_clock());

            emitStatus("__________________________\n  Notification Received\n    " +
                       notification + "\n__________________________\n");

            if (notification.find("ntn_AmpStopped") != std::string::npos) {
                ampStopped = true;
            } else if (notification.find("ntn_AmpPowerOff") != std::string::npos) {
                if (ampStopped) {
                    pendingRecovery = true;
                }
            } else if (notification.find("ntn_AmpStarted") != std::string::npos) {
                if (pendingRecovery && streamLost_) {
                    // Stop+poweroff was pending but amp restarted externally before
                    // we could reinitialize — use passive recovery instead
                    pendingRecovery = false;
                    ampStopped = false;
                    attemptRecovery(false);
                } else if (streamLost_) {
                    // Stream died, amp restarted without power cycle — passive recovery
                    ampStopped = false;
                    attemptRecovery(false);
                } else {
                    // Normal restart while stream is alive (e.g. sample rate change)
                    ampStopped = false;
                    pendingRecovery = false;
                    sampleRateChangeDetected_ = true;
                }
            }
        }
    }
}

bool EGIAmpClient::shouldAlign() const {
    // Align whenever the *configured* mode is decimated — the FPGA anti-alias
    // filter is what introduces the EEG-vs-DIN and EEG-vs-physio skew we correct.
    // Native / fast-recovery rates have no filter, so no alignment.
    //
    // We trust the user's attempted config: at an ambiguous rate (500/1000 Hz,
    // where native and decimated are indistinguishable in the stream), we assume
    // an already-running stream matches what the user configured.
    return getFilterDelaySeconds(details_.amplifierType, config_.sampleRate,
                                 config_.fastRecovery) > 0.0;
}

void EGIAmpClient::applyAlignment(const int physioChannelCount) {
    // Timestamp offset realigns the whole EEG+physio block with the unfiltered DIN:
    // the ADC filter delay always, plus the FPGA filter delay in decimated mode.
    const double adcDelaySeconds = adcDelayMs(details_.amplifierType, config_.sampleRate) / 1000.0;
    if (shouldAlign()) {
        const double delaySeconds = getFilterDelaySeconds(details_.amplifierType,
                                                          config_.sampleRate,
                                                          config_.fastRecovery);
        streamer_.setTimestampOffset(delaySeconds + adcDelaySeconds);
        if (delaySeconds > 0) {
            emitStatus("Timestamp alignment enabled: " +
                       std::to_string(static_cast<int>(delaySeconds * 1000)) + " ms offset.\n");
        }
        if (ampRestarted_ && !weInitializedAmp_) {
            emitStatus("Warning: After passive recovery, timestamp alignment may be inaccurate "
                       "(unknown if external app used native or decimated mode).\n");
        }
    } else {
        streamer_.setTimestampOffset(adcDelaySeconds);
    }

    // Physio delay line realigns the PIB/physio channels with the FPGA-filtered
    // EEG *within* the stream (the PIB path leads the EEG by physioAlignDelayMs).
    // The skew is a fixed ~33 ms physical delay that the device quantizes to whole
    // samples, so the *observed* skew is floor(33 ms x rate): 8 samples @ 250 Hz
    // and 16 @ 500 Hz (both = 32 ms), 33 @ 1000 Hz. We reproduce that quantization
    // with integer (floor) division — round() would over-delay 500 Hz by a sample.
    int physioDelaySamples = 0;
    if (shouldAlign() && physioChannelCount > 0 && config_.physioAlignDelayMs > 0) {
        physioDelaySamples = config_.physioAlignDelayMs * config_.sampleRate / 1000;
    }
    physioDelay_.configure(physioChannelCount, physioDelaySamples);
    if (physioDelaySamples > 0) {
        const int appliedMs = physioDelaySamples * 1000 / config_.sampleRate;
        emitStatus("Physio alignment: delaying PNS by " +
                   std::to_string(physioDelaySamples) + " samples (~" +
                   std::to_string(appliedMs) + " ms).\n");
    }
}

void EGIAmpClient::readPacketFormat2() {
    auto& stream = connection_.dataStream();
    uint64_t lastPacketCounter = 0;
    int nChannels = details_.channelCount;
    bool firstPacketReceived = false;
    // After a cmd_Start the NA500 first sends leftover packets from its previous
    // stream (old counter and clock, possibly from an earlier session); its own
    // counter then restarts at 0. Bounded so a missed reset cannot stall the stream.
    constexpr int MAX_STALE_PACKETS = 128;
    int staleToSkip = details_.amplifierType == AmplifierType::NA500 && weInitializedAmp_
                          ? MAX_STALE_PACKETS : 0;

    // Sample rate change detection
    bool measuringNewRate = false;
    uint64_t rateCheckStartTimestamp = 0;
    uint64_t rateCheckStartCounter = 0;
    int rateCheckSampleCount = 0;
    constexpr int RATE_CHECK_SAMPLES = 500;  // Samples to measure over

    stream.clear();
    emitStatus("Starting stream.\n");

    while (!stopFlag_) {
        // Inner read loop — reads packets until stream dies or stopFlag
        while (stream.good() && !stopFlag_) {
            AmpDataPacketHeader header{};
            stream.clear();
            connection_.setDataStreamTimeout(std::chrono::seconds(5));
            stream.read(reinterpret_cast<char*>(&header), sizeof(header));

            // Capture arrival time before any per-sample processing so that
            // all samples in this batch share the same base timestamp. Subtract
            // the system/pipeline delay (firmware + network + read path) so the
            // timestamp reflects digitization time, not arrival. This flows to
            // both the EEG/physio chunk and the DIN events (derived below), and
            // is on top of the decimated-only filter offset applied in pushChunk.
            double batchTimestamp = lsl::local_clock() -
                config_.systemDelayMs.value_or(
                    defaultSystemDelayMs(details_.amplifierType, config_.sampleRate)) / 1000.0;

            header.ampID = big_to_native(header.ampID);
            header.length = big_to_native(header.length);

            // A fallback layout chosen while streaming: if the connected net is not
            // recognized, close the outlets so they are rebuilt with it below.
            const int fallback = fallbackRequest_.exchange(NO_FALLBACK_REQUEST);
            if (fallback != NO_FALLBACK_REQUEST && fallback != config_.fallbackNetCode) {
                config_.fallbackNetCode = fallback;
                if (streamer_.hasOutlet() && !netRecognized_ && !impedanceModeActive_) {
                    emitStatus("Fallback layout changed; recreating LSL outlets.\n");
                    streamer_.closeOutlet();
                    dinStreamer_.closeOutlet();
                    spo2Streamer_.closeOutlet();
                    hasLastSpO2_ = false;
                    samplesSinceLastSpO2Push_ = 0;
                }
            }

            int nSamples = header.length / sizeof(PacketFormat2);
            int uniquePackets = 0;

            // Accumulate samples for chunk push
            std::vector<std::vector<int32_t>> chunkInt32;
            std::vector<std::vector<float>> chunkFloat;

            // DIN change events (value + sample index within batch)
            struct DINEvent { int32_t value; int sampleIndex; };
            std::vector<DINEvent> dinEvents;

            // SpO2 events (raw auxiliary values + sample index within batch)
            struct SpO2Event { uint8_t status; uint8_t sp02; uint16_t heartRate; int sampleIndex; };
            std::vector<SpO2Event> spo2Events;

            for (int s = 0; s < nSamples && stream.good(); s++) {
                PacketFormat2 packet{};
                stream.read(reinterpret_cast<char*>(&packet), sizeof(PacketFormat2));

                if (staleToSkip > 0) {
                    if (packet.packetCounter != 0) {
                        --staleToSkip;
                        continue;
                    }
                    staleToSkip = 0;
                }

                if (!streamer_.hasOutlet()) {
                    // Determine channel count and sensor from net code
                    netRecognized_ = getChannelCountFromNetCode(static_cast<NetCode>(packet.netCode)) > 0;
                    details_.netCode = resolveNetCode(packet.netCode);
                    const int detectedChannels = getChannelCountFromNetCode(details_.netCode);
                    nChannels = detectedChannels > 0 ? detectedChannels : details_.channelCount;
                    if (detectedChannels == 0) {
                        emitStatus("Net not recognized: streaming without a sensor layout. Choose a "
                                   "Fallback Layout; changing it later recreates the LSL stream, so "
                                   "choose it before recording.\n");
                    }

                    emitStatus(std::string("Sensor: ") + netCodeName(details_.netCode) + "\n");
                    emitSensor(details_.netCode);

                    // Use the pre-queried Physio16 connection status
                    // (queried in startStreaming() or reQueryPhysioStatus())
                    int physioChannelCount = 0;
                    if (physioConnectionStatus_ == 1 || physioConnectionStatus_ == 2) {
                        physioChannelCount = 16;
                    } else if (physioConnectionStatus_ == 3) {
                        physioChannelCount = 32;
                    }

                    // +1 for Cz reference channel (always zero, appended to EEG data)
                    int eegChannelCount = nChannels + 1;
                    emitChannelCount(eegChannelCount + physioChannelCount);

                    // Create LSL outlet for EEG (+ Physio if connected)
                    std::string streamName = config_.streamName();
                    streamer_.createOutlet(streamName, eegChannelCount, physioChannelCount, 0,
                                           config_.sampleRate, config_.serverAddress, details_,
                                           config_.nativeFormat,
                                           config_.modeSuffix(usesNativeRate(
                                               details_.amplifierType, config_.sampleRate,
                                               config_.fastRecovery)));

                    // Create separate DIN event stream (irregular rate, no filter delay)
                    dinStreamer_.createDINOutlet(streamName + "_DIN", config_.serverAddress);

                    // Create separate SpO2 stream if requested (irregular rate, no filter delay)
                    if (config_.spo2) {
                        spo2Streamer_.createSpO2Outlet(streamName + "_SpO2", config_.serverAddress, details_);
                        hasLastSpO2_ = false;
                        samplesSinceLastSpO2Push_ = 0;
                    }

                    // Apply timestamp offset + physio delay for filter compensation
                    applyAlignment(physioChannelCount);

                    // Create LSL outlet for impedance if enabled and start scanning
                    if (config_.impedance && impedanceMeasurement_) {
                        std::string impedanceStreamName = streamName + "_Impedance";
                        impedanceStreamer_.createImpedanceOutlet(impedanceStreamName, nChannels,
                                                                 config_.serverAddress, details_);
                        emitStatus("Impedance stream created.\n");

                        // Configure and start the impedance measurement.
                        impedanceMeasurement_->setChannelCount(nChannels);
                        impedanceMeasurement_->setNetSize(getChannelCountFromNetCode(details_.netCode));
                        impedanceMeasurement_->startContinuousScan(impedanceStreamer_);
                        emitStatus("Impedance scanning started.\n");
                        impedanceModeActive_ = true;
                    }
                }

                // Check for dropped or duplicate packets
                if (packet.packetCounter != 0 &&
                    packet.packetCounter != lastPacketCounter + 1 &&
                    packet.packetCounter != lastPacketCounter &&
                    lastPacketCounter != 0) {
                    emitStatus("Packet(s) Dropped: " +
                               std::to_string(packet.packetCounter - lastPacketCounter));
                } else if (firstPacketReceived && packet.packetCounter == lastPacketCounter) {
                    // For sample rates < 1000, duplicates are sent - skip them
                    continue;
                }

                if (lastPacketCounter == 0 && !firstPacketReceived) {
                    emitStatus("Stream Started.\n");
                }

                if (lastPacketCounter == 0) {
                    firstPacketReceived = true;
                }

                lastPacketCounter = packet.packetCounter;
                uniquePackets++;

                // Sample rate change detection
                if (sampleRateChangeDetected_ && !measuringNewRate) {
                    // Start measuring new rate
                    measuringNewRate = true;
                    rateCheckStartTimestamp = packet.timeStamp;
                    rateCheckStartCounter = packet.packetCounter;
                    rateCheckSampleCount = 0;
                    emitStatus("Amp restarted detected, measuring new sample rate...\n");
                }

                if (measuringNewRate) {
                    rateCheckSampleCount++;
                    if (rateCheckSampleCount >= RATE_CHECK_SAMPLES) {
                        // Calculate new sample rate
                        uint64_t durationUs = packet.timeStamp - rateCheckStartTimestamp;
                        if (durationUs > 0) {
                            double durationSec = static_cast<double>(durationUs) / 1000000.0;
                            double measuredRate = (rateCheckSampleCount - 1) / durationSec;

                            // Snap to standard rates (250 ... 16000)
                            int newRate;
                            if (measuredRate < 375) newRate = 250;
                            else if (measuredRate < 750) newRate = 500;
                            else if (measuredRate < 1500) newRate = 1000;
                            else if (measuredRate < 3000) newRate = 2000;
                            else if (measuredRate < 6000) newRate = 4000;
                            else if (measuredRate < 12000) newRate = 8000;
                            else newRate = 16000;

                            if (newRate != config_.sampleRate) {
                                emitStatus("Sample rate changed from " +
                                           std::to_string(config_.sampleRate) + " Hz to " +
                                           std::to_string(newRate) + " Hz, recreating LSL outlets...\n");
                                config_.sampleRate = newRate;

                                // Recreate LSL outlets with new rate
                                streamer_.closeOutlet();
                                dinStreamer_.closeOutlet();
                                spo2Streamer_.closeOutlet();
                                std::string streamName = config_.streamName();
                                int physioChCount = (physioConnectionStatus_ == 3) ? 32 :
                                                    (physioConnectionStatus_ > 0) ? 16 : 0;
                                streamer_.createOutlet(streamName, nChannels + 1, physioChCount, 0,
                                                       config_.sampleRate, config_.serverAddress, details_,
                                                       config_.nativeFormat,
                                                       config_.modeSuffix(usesNativeRate(
                                                           details_.amplifierType, config_.sampleRate,
                                                           config_.fastRecovery)));
                                dinStreamer_.createDINOutlet(streamName + "_DIN", config_.serverAddress);
                                if (config_.spo2) {
                                    spo2Streamer_.createSpO2Outlet(streamName + "_SpO2", config_.serverAddress, details_);
                                    hasLastSpO2_ = false;
                                    samplesSinceLastSpO2Push_ = 0;
                                }

                                // Apply timestamp offset + physio delay for the new rate
                                applyAlignment(physioChCount);

                                // Recreate impedance outlet and restart scanning if active
                                if (impedanceModeActive_ && impedanceMeasurement_) {
                                    impedanceMeasurement_->stop();
                                    impedanceStreamer_.closeOutlet();
                                    std::string impedanceStreamName = streamName + "_Impedance";
                                    impedanceStreamer_.createImpedanceOutlet(impedanceStreamName, nChannels,
                                                                             config_.serverAddress, details_);
                                    impedanceMeasurement_->setSampleRate(config_.sampleRate);
                                    impedanceMeasurement_->setNetSize(getChannelCountFromNetCode(details_.netCode));
                                    impedanceMeasurement_->startContinuousScan(impedanceStreamer_);
                                }
                            } else {
                                emitStatus("Sample rate unchanged at " +
                                           std::to_string(config_.sampleRate) + " Hz\n");
                            }
                        }
                        measuringNewRate = false;
                        sampleRateChangeDetected_ = false;
                    }
                }

                // Timestamp logging (periodic)
                if (lastTimeStamp_ != 0 &&
                    (packet.packetCounter % (config_.sampleRate / 2)) == 0) {
                    lastTimeStamp_ = packet.timeStamp;
                    lastPacketCounterWithTimeStamp_ = packet.packetCounter;
                } else if (lastTimeStamp_ == 0) {
                    emitStatus("Time Stamp: " + std::to_string(packet.timeStamp));
                    lastTimeStamp_ = packet.timeStamp;
                    lastPacketCounterWithTimeStamp_ = packet.packetCounter;
                }

                // Build EEG sample (PacketFormat2 is little endian natively)
                int physioChannels = (physioConnectionStatus_ == 3) ? 32 :
                                     (physioConnectionStatus_ > 0) ? 16 : 0;

                // Gather the connected physio (PIB) channels as raw int32 ADC
                // counts in outlet order [PIB1 0-15][PIB2 0-15], then run them
                // through the delay line so the physio is realigned with the
                // FPGA-filtered EEG (zeros during the warm-up window). Done on raw
                // counts so the same delay serves both the native and float paths.
                int32_t physioRaw[32];
                int physioN = 0;
                if (details_.amplifierType == AmplifierType::NA500) {
                    // NA500: physio 1-8 in pib1_Data[0-7], 9-16 in pib2_Data[0-7].
                    for (int ch = 0; ch < 8; ch++) physioRaw[physioN++] = packet.pib1_Data[ch];
                    for (int ch = 0; ch < 8; ch++) physioRaw[physioN++] = packet.pib2_Data[ch];
                } else if (physioConnectionStatus_ & 0x01) {
                    for (int ch = 0; ch < 16; ch++) physioRaw[physioN++] = packet.pib1_Data[ch];
                }
                if (details_.amplifierType != AmplifierType::NA500 && (physioConnectionStatus_ & 0x02)) {
                    for (int ch = 0; ch < 16; ch++) physioRaw[physioN++] = packet.pib2_Data[ch];
                }
                physioDelay_.process(physioRaw, physioN);

                if (config_.nativeFormat) {
                    // Native format: push raw int32 ADC counts
                    std::vector<int32_t> rawSamples;
                    rawSamples.reserve(nChannels + 1 + physioChannels);

                    for (int ch = 0; ch < nChannels; ch++) {
                        rawSamples.push_back(packet.eegData[ch]);
                    }
                    rawSamples.push_back(0);  // Cz reference channel

                    for (int i = 0; i < physioN; i++) {
                        rawSamples.push_back(physioRaw[i]);
                    }

                    chunkInt32.push_back(std::move(rawSamples));
                } else {
                    // Default: convert to float microvolts
                    std::vector<float> eegSamples;
                    eegSamples.reserve(nChannels + 1 + physioChannels);

                    for (int ch = 0; ch < nChannels; ch++) {
                        eegSamples.push_back(static_cast<float>(packet.eegData[ch]) *
                                             details_.scalingFactor);
                    }
                    eegSamples.push_back(0.0f);  // Cz reference channel

                    // PIB channels 1-8 use negative scaling, 9-16 use positive
                    // scaling; the pattern repeats for each 16-channel port.
                    for (int i = 0; i < physioN; i++) {
                        // NA500 physio runs at the EEG's gain by default (12).
                        const float scale = details_.amplifierType == AmplifierType::NA500
                                                ? details_.scalingFactor
                                                : (i % 16 < 8) ? PHYSIO_SCALING_1_8
                                                               : PHYSIO_SCALING_9_16;
                        eegSamples.push_back(static_cast<float>(physioRaw[i]) * scale);
                    }

                    chunkFloat.push_back(std::move(eegSamples));
                }

                // Track DIN changes (pushed after the loop with per-sample timestamps).
                // The NA500's first reserved byte carries its event inputs: bit 0 photocell
                // and bit 1 audio (both active-low, 1 when idle or unplugged), bit 2 BNC in
                // (a 1 ms event at each rising edge). Reported as DIN bits 17, 18 and 16.
                const uint8_t eventBits = details_.amplifierType == AmplifierType::NA500
                                              ? packet.reserved[0] & 0x07 : 0x03;
                if (packet.digitalInputs != lastDINValue_ || eventBits != lastEventBits_) {
                    int32_t active = static_cast<uint16_t>(~packet.digitalInputs);
                    if (eventBits & 0x04) active |= 0x10000;
                    if (!(eventBits & 0x01)) active |= 0x20000;
                    if (!(eventBits & 0x02)) active |= 0x40000;
                    dinEvents.push_back({active, uniquePackets - 1});  // 0-based index among unique samples
                    lastDINValue_ = packet.digitalInputs;
                    lastEventBits_ = eventBits;
                }

                if (config_.spo2) {
                    // NA500 always carries SpO2 in pib1_aux. Non-NA500 Physio16 uses
                    // pib2_aux if only port 2 is connected (or if port 1 has no aux data
                    // while port 2 does).
                    const PacketFormat2_PIB_AUX* aux = &packet.pib1_aux;
                    if (details_.amplifierType != AmplifierType::NA500) {
                        if (physioConnectionStatus_ == 2 ||
                            ((physioConnectionStatus_ & 0x02) &&
                             packet.pib1_aux.status == 0 && packet.pib2_aux.status != 0)) {
                            aux = &packet.pib2_aux;
                        }
                    }
                    const uint8_t status = aux->status;
                    const uint8_t rawSpO2 = aux->sp02;
                    const uint16_t rawHr = static_cast<uint16_t>(aux->heartRate[0]) |
                                           (static_cast<uint16_t>(aux->heartRate[1]) << 8);
                    const uint64_t heartbeatSamples =
                        static_cast<uint64_t>(std::max(1, config_.sampleRate));
                    if (!hasLastSpO2_ ||
                        status != lastSpO2Status_ ||
                        rawSpO2 != lastSpO2Value_ ||
                        rawHr != lastSpO2HeartRate_ ||
                        ++samplesSinceLastSpO2Push_ >= heartbeatSamples) {
                        spo2Events.push_back({status, rawSpO2, rawHr, uniquePackets - 1});
                        hasLastSpO2_ = true;
                        lastSpO2Status_ = status;
                        lastSpO2Value_ = rawSpO2;
                        lastSpO2HeartRate_ = rawHr;
                        samplesSinceLastSpO2Push_ = 0;
                    }
                }

                // Feed samples to impedance measurement if impedance mode is active
                if (impedanceModeActive_ && impedanceMeasurement_) {
                    impedanceMeasurement_->feedSample(packet);
                }
            }

            // Push accumulated EEG chunk with batch arrival timestamp
            if (!chunkInt32.empty()) {
                streamer_.pushChunkInt32(chunkInt32, batchTimestamp);
            }
            if (!chunkFloat.empty()) {
                streamer_.pushChunk(chunkFloat, batchTimestamp);
            }

            // Push DIN change events with per-sample timestamps.
            // batchTimestamp corresponds to the last sample; earlier samples
            // are offset backwards by their distance from the end.
            if (!dinEvents.empty() && uniquePackets > 0) {
                double sampleInterval = 1.0 / config_.sampleRate;
                for (const auto& ev : dinEvents) {
                    double t = batchTimestamp - (uniquePackets - 1 - ev.sampleIndex) * sampleInterval;
                    dinStreamer_.pushDINEvent(ev.value, t);
                }
            }

            if (!spo2Events.empty() && uniquePackets > 0) {
                const double sampleInterval = 1.0 / config_.sampleRate;
                for (const auto& ev : spo2Events) {
                    const double t = batchTimestamp - (uniquePackets - 1 - ev.sampleIndex) * sampleInterval;
                    const float spo2Val = (ev.sp02 >= 1 && ev.sp02 <= 100)
                                              ? static_cast<float>(ev.sp02)
                                              : std::numeric_limits<float>::quiet_NaN();
                    const float hrVal = (ev.heartRate >= 1 && ev.heartRate < 511)
                                            ? static_cast<float>(ev.heartRate)
                                            : std::numeric_limits<float>::quiet_NaN();
                    spo2Streamer_.pushSpO2Sample(spo2Val, hrVal, static_cast<float>(ev.status), t);
                }
            }
        }

        // Inner loop exited — stream lost or stopFlag
        if (stopFlag_) {
            break;
        }

        // Stream lost — wait for notification thread to recover
        emitError("The stream was lost. Waiting for amplifier restart...\n");
        streamLost_ = true;

        {
            std::unique_lock<std::mutex> lock(recoveryMutex_);
            bool recovered = recoveryCv_.wait_for(lock, std::chrono::seconds(120), [this] {
                return ampRestarted_.load() || stopFlag_.load();
            });

            if (!recovered || stopFlag_) {
                emitError("Recovery timed out. Stopping.");
                break;
            }
        }

        // Recovery succeeded — reset local state for re-entry into inner loop
        emitStatus("Stream recovered. Resuming data reading.\n");
        lastPacketCounter = 0;
        firstPacketReceived = false;
        staleToSkip = details_.amplifierType == AmplifierType::NA500 && weInitializedAmp_
                          ? MAX_STALE_PACKETS : 0;
        measuringNewRate = false;
        rateCheckSampleCount = 0;
        lastTimeStamp_ = 0;
        lastPacketCounterWithTimeStamp_ = 0;
        hasLastSpO2_ = false;
        samplesSinceLastSpO2Push_ = 0;
        ampRestarted_ = false;
        nChannels = details_.channelCount;
        // Drop buffered pre-loss physio so it isn't emitted into post-recovery EEG.
        // If the outlet is recreated (settings changed), applyAlignment() will
        // reconfigure the line; otherwise the reused outlet keeps its sizing.
        physioDelay_.reset();

        // attemptRecovery() reconnected the data stream and sent cmd_ListenToAmp.
        // If settings changed, the outlet was closed and !streamer_.hasOutlet()
        // will trigger recreation on first packet. Otherwise we reuse the outlet.
        stream.clear();
    }
}

bool EGIAmpClient::attemptRecovery(const bool reinitialize) {
    const int attempt = ++recoveryAttempts_;
    if (attempt > 5) {
        emitError("Maximum recovery attempts (5) exceeded. Giving up.");
        stopFlag_ = true;
        recoveryCv_.notify_all();
        return false;
    }

    emitStatus("Attempting stream recovery (attempt " + std::to_string(attempt) + "/5)...\n");

    try {
        const int previousRate = config_.sampleRate;
        const int previousPhysioStatus = physioConnectionStatus_;

        if (reinitialize) {
            // Proactive recovery: reinitialize the amp with our original settings.
            // initAmplifier() uses only the command stream, which is safe while the
            // reader thread is still trying to read from the data stream.
            emitStatus("Reinitializing amplifier with original settings...\n");
            initAmplifier();
            weInitializedAmp_ = true;

            // Wait for reader thread to detect stream loss before touching data stream.
            // The reader has a 5-second timeout, so this resolves quickly.
            for (int i = 0; i < 100 && !streamLost_ && !stopFlag_; i++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (stopFlag_) return false;
            if (!streamLost_) {
                emitError("Reader thread did not detect stream loss within timeout.");
                return false;
            }
        }

        // At this point, streamLost_ is true and reader thread is blocked on CV.
        // Safe to touch the data stream.

        // Reconnect data stream. NA500: keep the persistent listening
        // connection instead — data resumes on the same socket after an amp
        // restart (verified on hardware), whereas a reconnected listener would
        // never receive data.
        if (details_.amplifierType != AmplifierType::NA500) {
            if (!connection_.reconnectDataStream()) {
                emitError("Failed to reconnect data stream during recovery.");
                return false;
            }
            dataListening_ = false;
        } else {
            connection_.dataStream().clear();
        }

        bool needsNewOutlet = false;

        if (!reinitialize) {
            // Passive recovery: detect the sample rate set by external app
            int newRate = detectSampleRate();
            if (newRate > 0) {
                config_.sampleRate = newRate;
                if (newRate != previousRate) {
                    emitStatus("Sample rate changed from " + std::to_string(previousRate) +
                               " Hz to " + std::to_string(newRate) + " Hz during recovery.\n");
                    needsNewOutlet = true;
                }
            } else {
                emitStatus("Warning: Could not detect sample rate after recovery, keeping " +
                           std::to_string(config_.sampleRate) + " Hz\n");
            }

            // Even when the rate matches, the mode (native vs decimated) might differ.
            // Close the outlet when we can't confirm the mode is the same.
            if (!needsNewOutlet && streamer_.hasOutlet()) {
                const bool modeAmbiguous =
                    config_.sampleRate >= minNativeRate(details_.amplifierType) &&
                    config_.sampleRate <= maxDecimatedRate(details_.amplifierType);
                if (modeAmbiguous && config_.fastRecovery && config_.sampleRate != 1000) {
                    // External apps (Net Station) use decimated mode at these
                    // rates, but we were configured native — assume mismatch.
                    needsNewOutlet = true;
                    emitStatus("Recreating outlet: our native " +
                               std::to_string(config_.sampleRate) +
                               " Hz vs external decimated " +
                               std::to_string(config_.sampleRate) + " Hz.\n");
                } else if (modeAmbiguous) {
                    // No way to distinguish native from decimated in the data
                    // stream at this rate. Trust user's configured mode selection.
                    // (1000 Hz native is offered by Net Station as "Fast Recovery",
                    // so at 1000 Hz we trust the config in either mode.)
                    emitStatus("Warning: Cannot verify whether the amplifier is running in native or "
                               "decimated mode at " + std::to_string(config_.sampleRate) +
                               " Hz. Assuming " +
                               std::string(config_.fastRecovery ? "native" : "decimated") +
                               " mode as configured.\n");
                }
                // Rates only one mode supports (NA400: 250, 2000+; NA500: 4000+)
                // always match.
            }

            weInitializedAmp_ = false;
        }
        // When reinitializing, settings are guaranteed to match — keep outlet

        // Re-query Physio16 status (also consumes any queued notifications
        // from initAmplifier() while looking for the physio response)
        reQueryPhysioStatus();

        // If physio connection changed, channel count in the outlet is wrong
        if (physioConnectionStatus_ != previousPhysioStatus) {
            needsNewOutlet = true;
            emitStatus("Physio16 connection changed, recreating outlet.\n");
        }

        // Disable impedance mode if it was active (restart changes amp config)
        if (impedanceModeActive_) {
            emitStatus("Disabling impedance mode after recovery (amp restart changes configuration).\n");
            if (impedanceMeasurement_) {
                impedanceMeasurement_->stop();
                impedanceMeasurement_.reset();
            }
            impedanceStreamer_.closeOutlet();
            impedanceModeActive_ = false;
        }

        if (needsNewOutlet) {
            streamer_.closeOutlet();
            dinStreamer_.closeOutlet();
            spo2Streamer_.closeOutlet();
        } else if (streamer_.hasOutlet()) {
            emitStatus("Reusing existing LSL outlet (settings unchanged).\n");
        }

        if (!reinitialize) {
            configureNA500Spo2();
        }

        // Start listening for data on the new stream (no-op on the NA500,
        // whose persistent connection is still registered as a listener)
        ensureListening();

        // Signal recovery to reader thread
        streamLost_ = false;
        ampRestarted_ = true;
        recoveryAttempts_ = 0;
        recoveryCv_.notify_all();

        emitStatus("Stream recovery successful.\n");
        return true;

    } catch (const std::exception& ex) {
        emitError(std::string("Recovery attempt failed: ") + ex.what());
        return false;
    } catch (...) {
        emitError("Recovery attempt failed with unknown error.");
        return false;
    }
}

void EGIAmpClient::reQueryPhysioStatus() {
    try {
        connection_.sendCommand("cmd_GetPhysioConnectionStatus", config_.amplifierId, 0, "0");

        auto& notifStream = connection_.notificationStream();
        const std::regex statusRegex(R"(ntn_PhysioConnectionStatus\s+\d+\s+\d+\s+\+(\d+))");

        const int attempts = details_.amplifierType == AmplifierType::NA500 ? 0 : 10;  // see startStreaming()
        for (int attempt = 0; attempt < attempts; attempt++) {
            notifStream.clear();
            connection_.setNotificationStreamTimeout(std::chrono::milliseconds(500));
            char notifBuffer[4096];
            notifStream.getline(notifBuffer, sizeof(notifBuffer));

            if (!notifStream.good()) {
                continue;
            }

            std::string notification(notifBuffer);
            std::smatch match;
            if (std::regex_search(notification, match, statusRegex)) {
                physioConnectionStatus_ = std::stoi(match[1].str());
                emitStatus("Physio16 connection status after recovery: " +
                           std::to_string(physioConnectionStatus_) + "\n");
                return;
            }
            // Log non-matching notifications consumed during physio query
            if (!notification.empty()) {
                emitStatus("(during physio re-query) " + notification + "\n");
            }
        }

        emitStatus("Physio16: query timed out during recovery, keeping previous status\n");
    } catch (...) {
        emitStatus("Physio16: query failed during recovery, keeping previous status\n");
    }
}

void EGIAmpClient::readPacketFormat1() {
    auto& stream = connection_.dataStream();
    int nChannels = details_.channelCount;
    bool firstPacketReceived = false;

    stream.clear();
    emitStatus("Starting stream.\n");

    while (stream.good() && !stopFlag_) {
        AmpDataPacketHeader header{};
        stream.read(reinterpret_cast<char*>(&header), sizeof(header));
        const double batchTimestamp = lsl::local_clock();

        header.ampID = big_to_native(header.ampID);
        header.length = big_to_native(header.length);

        const int nSamples = header.length / sizeof(PacketFormat1);
        std::vector<std::vector<float>> chunk;

        for (int s = 0; s < nSamples && stream.good(); s++) {
            PacketFormat1 packet{};
            stream.clear();
            connection_.setDataStreamTimeout(std::chrono::seconds(1));
            stream.read(reinterpret_cast<char*>(&packet), sizeof(PacketFormat1));

            if (!firstPacketReceived) {
                firstPacketReceived = true;
                emitStatus("Stream Started.\n");

                // Extract net code from header
                const auto* headerBytes = reinterpret_cast<uint8_t*>(packet.header);
                uint8_t netCodeByte = (headerBytes[26] & 0x78) >> 3;
                details_.netCode = resolveNetCode(netCodeByte);

                int detectedChannels = getChannelCountFromNetCode(details_.netCode);
                if (detectedChannels > 0) {
                    nChannels = detectedChannels;
                }

                emitStatus(std::string("Sensor: ") + netCodeName(details_.netCode) + "\n");
                emitSensor(details_.netCode);
                // +1 for Cz reference channel
                emitChannelCount(nChannels + 1);

                // Create LSL outlet (no Physio16 or DIN support for PacketFormat1)
                // Note: PacketFormat1 (NA300) already provides float data, so nativeFormat
                // doesn't apply - we always use float for Format1
                std::string streamName = config_.streamName();
                streamer_.createOutlet(streamName, nChannels + 1, 0, 0,
                                       config_.sampleRate, config_.serverAddress, details_,
                                       false);  // Format1 is always float
                if (config_.spo2) {
                    emitStatus("SpO2 is not supported on Packet Format 1 amplifiers.\n");
                }
            }

            // Convert endianness and accumulate sample
            std::vector<float> sample;
            sample.reserve(nChannels + 1);
            for (int i = 0; i < nChannels; i++) {
                float val = packet.eeg[i];
                big_to_native_inplace(val);
                sample.push_back(val);
            }
            sample.push_back(0.0f);  // Cz reference channel
            chunk.push_back(std::move(sample));
        }

        if (!chunk.empty()) {
            streamer_.pushChunk(chunk, batchTimestamp);
        }
    }

    if (!stream.good() && !stopFlag_) {
        emitError("The stream was lost.");
    }
}

} // namespace egiamp
