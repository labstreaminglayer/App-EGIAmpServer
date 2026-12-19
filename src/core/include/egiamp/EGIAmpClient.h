#ifndef EGIAMP_EGIAMPCLIENT_H
#define EGIAMP_EGIAMPCLIENT_H

#include "AmpServerConfig.h"
#include "AmpServerConnection.h"
#include "AmpServerProtocol.h"
#include "ImpedanceMeasurement.h"
#include "LSLStreamer.h"
#include "PhysioDelayLine.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace egiamp {

using StatusCallback = std::function<void(const std::string&)>;
using ErrorCallback = std::function<void(const std::string&)>;
using ChannelCountCallback = std::function<void(int)>;
using SensorCallback = std::function<void(NetCode)>;

struct AmplifierDetails {
    std::string serialNumber;
    std::string firmwareVersion;
    AmplifierType amplifierType = AmplifierType::Unknown;
    PacketType packetType = PacketType::Format1;
    NetCode netCode = NetCode::Unknown;
    int channelCount = 0;
    float scalingFactor = 0.0f;
};

class EGIAmpClient {
public:
    EGIAmpClient();
    ~EGIAmpClient();

    EGIAmpClient(const EGIAmpClient&) = delete;
    EGIAmpClient& operator=(const EGIAmpClient&) = delete;

    void setConfig(const AmpServerConfig& config);
    const AmpServerConfig& config() const { return config_; }

    bool connect();
    void disconnect();
    bool isConnected() const;
    bool isStreaming() const;

    bool startStreaming();
    void stopStreaming();

    // Dynamic impedance mode control (for GUI toggle while streaming)
    // Returns false if not currently streaming or if operation fails
    bool startImpedanceMode();
    void stopImpedanceMode();
    bool isImpedanceModeActive() const;

    // NA500 only: fire one TTL pulse of the given width on the BNC output.
    // Needs a running stream. Net Station offers 100-1600 us.
    static constexpr int BNC_OUT_MIN_PULSE_US = 100;
    static constexpr int BNC_OUT_MAX_PULSE_US = 1600;
    static constexpr int BNC_OUT_DEFAULT_PULSE_US = 1000;
    bool triggerBncOut(int widthUs);

    // Shutdown the Amp Server process (cmd_Exit)
    // Warning: This terminates the Amp Server and will disconnect all clients
    bool shutdownAmpServer();

    // Query amp state - returns true if amp is already running, updates detectedSampleRate
    bool queryAmpState();
    int detectedSampleRate() const { return detectedSampleRate_; }
    bool ampWasRunning() const { return ampWasRunning_; }
    NetCode detectedNetCode() const { return detectedNetCode_; }
    // Whether the streaming net's code was recognized (true until the stream reports one).
    bool netRecognized() const { return netRecognized_; }
    // Change the fallback layout while streaming. The reader thread applies it and, if the
    // connected net is not recognized, recreates the LSL outlets with that layout.
    void requestFallbackNetCode(int code) { fallbackRequest_ = code; }
    int physioConnectionStatus() const { return physioConnectionStatus_; }

    const AmplifierDetails& amplifierDetails() const { return details_; }

    void setStatusCallback(StatusCallback cb) { statusCallback_ = std::move(cb); }
    void setErrorCallback(ErrorCallback cb) { errorCallback_ = std::move(cb); }
    void setChannelCountCallback(ChannelCountCallback cb) { channelCountCallback_ = std::move(cb); }
    void setSensorCallback(SensorCallback cb) { sensorCallback_ = std::move(cb); }

    void run();

private:
    void emitStatus(const std::string& message) const;
    void emitError(const std::string& message) const;
    void emitChannelCount(int count) const;
    void emitSensor(NetCode code) const;
    NetCode resolveNetCode(uint8_t reported) const;

    bool queryAmplifierDetails();
    bool waitForAmpPowerOn(int timeoutSeconds);
    void ensureListening();
    bool isAmplifierStreaming();
    int detectSampleRate();  // Returns detected sample rate, or 0 if detection failed
    bool initAmplifier();
    void haltAmplifier();
    void enableNA500FrontEnd();  // no-op on other models
    void configureNA500BncInput();  // width before mode; throws on rejection
    void configureNA500Spo2();      // NA500: cmd_SetSpo2Enable when config_.spo2 is true

    void readPacketFormat1();
    void readPacketFormat2();
    void processNotifications();

    bool attemptRecovery(bool reinitialize);
    void reQueryPhysioStatus();

    // Whether EEG/DIN timestamp alignment and physio delay should be applied for
    // the current config: true iff the configured mode is decimated (has an FPGA
    // anti-alias filter). We trust the user's attempted config and assume an
    // already-running stream matches it at ambiguous rates (500/1000 Hz).
    bool shouldAlign() const;
    // (Re)apply timestamp offset and (re)configure the physio delay line for the
    // current config. Call after each outlet (re)creation.
    void applyAlignment(int physioChannelCount);

    bool cmd_ImpedanceAcquisitionState();
    static bool commandCompleted(const std::string& response);

    AmpServerConfig config_;
    AmpServerConnection connection_;
    LSLStreamer streamer_;
    LSLStreamer dinStreamer_;
    LSLStreamer spo2Streamer_;
    LSLStreamer impedanceStreamer_;
    LSLStreamer notificationStreamer_;
    AmplifierDetails details_;
    std::unique_ptr<ImpedanceMeasurement> impedanceMeasurement_;
    PhysioDelayLine physioDelay_;  // Delays Physio16 to realign it with the FPGA-filtered EEG

    std::atomic<bool> stopFlag_{false};
    std::atomic<bool> sampleRateChangeDetected_{false};  // Set when ntn_AmpStarted received
    std::atomic<bool> impedanceModeActive_{false};  // Dynamic impedance mode state
    static constexpr int NO_FALLBACK_REQUEST = -2;
    std::atomic<int> fallbackRequest_{NO_FALLBACK_REQUEST};
    std::atomic<bool> netRecognized_{true};
    std::atomic<bool> streamLost_{false};       // Data stream died, waiting for recovery
    std::atomic<bool> ampRestarted_{false};     // Recovery complete, reader thread should resume
    std::atomic<int> recoveryAttempts_{0};      // Number of recovery attempts since last success
    std::mutex recoveryMutex_;
    std::condition_variable recoveryCv_;
    bool weInitializedAmp_{false};  // Track if we initialized the amp (vs. it was already running)
    bool ampWasRunning_{false};     // Was the amp running when we queried state?
    int detectedSampleRate_{0};     // Sample rate detected from running amp
    NetCode detectedNetCode_{NetCode::Unknown};  // Sensor net code detected from running amp
    int physioConnectionStatus_{0};  // 0=none, 1=port1(16ch), 2=port2(16ch), 3=both(32ch)
    // Whether cmd_ListenToAmp has been sent on the current data connection.
    // Used by the NA500 code paths, which keep one persistent listening
    // connection for the whole session (see ensureListening()).
    bool dataListening_{false};
    std::unique_ptr<std::thread> readerThread_;
    std::unique_ptr<std::thread> notificationThread_;

    uint64_t lastPacketCounter_ = 0;
    uint64_t lastTimeStamp_ = 0;
    uint64_t lastPacketCounterWithTimeStamp_ = 0;
    uint16_t lastDINValue_ = 0xFFFF;  // DINs are active-low; 0xFFFF = idle
    uint8_t lastEventBits_ = 0x03;     // NA500 PHOT/AUDO/BNC-in bits, reported as DIN bits 17/18/16
    bool hasLastSpO2_ = false;
    uint8_t lastSpO2Status_ = 0;
    uint8_t lastSpO2Value_ = 0;
    uint16_t lastSpO2HeartRate_ = 0;
    uint64_t samplesSinceLastSpO2Push_ = 0;
    // BNC output pulse width last sent on this connection; 0 = output not yet
    // put in manual mode on this connection.
    int bncOutWidthUs_ = 0;

    StatusCallback statusCallback_;
    ErrorCallback errorCallback_;
    ChannelCountCallback channelCountCallback_;
    SensorCallback sensorCallback_;
};

} // namespace egiamp

#endif // EGIAMP_EGIAMPCLIENT_H
