#include "egiamp/AmpServerConfig.h"

#include <pugixml.hpp>

namespace egiamp {

std::string AmpServerConfig::streamName() const {
    if (serverAddress == "localhost" || serverAddress.compare(0, 4, "127.") == 0)
        return "EGINetAmp_mock";
    // Use the last octet of the address so amps at non-default addresses
    // (e.g. .62) get distinct stream names. .51/.52 keep their historic names.
    const auto lastDot = serverAddress.rfind('.');
    if (lastDot != std::string::npos && lastDot + 1 < serverAddress.size()) {
        const std::string octet = serverAddress.substr(lastDot + 1);
        if (!octet.empty() && octet.find_first_not_of("0123456789") == std::string::npos) {
            return "EGINetAmp_" + octet;
        }
    }
    return "EGINetAmp_51";
}

AmpServerConfig AmpServerConfig::loadFromFile(const std::string& filename) {
    pugi::xml_document doc;
    pugi::xml_parse_result result = doc.load_file(filename.c_str());

    if (!result) {
        throw ConfigError(std::string("Cannot read config file: ") + result.description());
    }

    AmpServerConfig config;

    // Navigate to ampserver settings
    auto ampserver = doc.child("ampserver");
    if (ampserver) {
        if (auto node = ampserver.child("address")) {
            config.serverAddress = node.text().as_string(config.serverAddress.c_str());
        }
        if (auto node = ampserver.child("commandport")) {
            config.commandPort = static_cast<uint16_t>(node.text().as_int(config.commandPort));
        }
        if (auto node = ampserver.child("notificationport")) {
            config.notificationPort = static_cast<uint16_t>(node.text().as_int(config.notificationPort));
        }
        if (auto node = ampserver.child("dataport")) {
            config.dataPort = static_cast<uint16_t>(node.text().as_int(config.dataPort));
        }
    }

    // Navigate to settings
    auto settings = doc.child("settings");
    if (settings) {
        if (auto node = settings.child("amplifierid")) {
            config.amplifierId = node.text().as_int(config.amplifierId);
        }
        if (auto node = settings.child("samplingrate")) {
            config.sampleRate = node.text().as_int(config.sampleRate);
        }
        if (auto node = settings.child("impedance")) {
            config.impedance = node.text().as_bool(config.impedance);
        }
        if (auto node = settings.child("nativeformat")) {
            config.nativeFormat = node.text().as_bool(config.nativeFormat);
        }
        if (auto node = settings.child("fastrecovery")) {
            config.fastRecovery = node.text().as_bool(config.fastRecovery);
        }
        if (auto node = settings.child("fallbacknetcode")) {
            config.fallbackNetCode = node.text().as_int(config.fallbackNetCode);
        }
        if (auto node = settings.child("tmsblanking")) {
            config.tmsBlanking = node.text().as_bool(config.tmsBlanking);
        }
        if (auto node = settings.child("spo2")) {
            config.spo2 = node.text().as_bool(config.spo2);
        }
        if (auto node = settings.child("physioaligndelayms")) {
            config.physioAlignDelayMs = node.text().as_int(config.physioAlignDelayMs);
        }
        if (auto node = settings.child("remoteport")) {
            config.remotePort = static_cast<uint16_t>(node.text().as_uint(config.remotePort));
        }
        if (auto node = settings.child("systemdelayms")) {
            config.systemDelayMs = node.text().as_double();
        }
    }

    return config;
}

void AmpServerConfig::saveToFile(const std::string& filename) const {
    pugi::xml_document doc;

    // Create ampserver section
    auto ampserver = doc.append_child("ampserver");
    ampserver.append_child("address").text().set(serverAddress.c_str());
    ampserver.append_child("commandport").text().set(commandPort);
    ampserver.append_child("notificationport").text().set(notificationPort);
    ampserver.append_child("dataport").text().set(dataPort);

    // Create settings section
    auto settings = doc.append_child("settings");
    settings.append_child("amplifierid").text().set(amplifierId);
    settings.append_child("samplingrate").text().set(sampleRate);
    settings.append_child("impedance").text().set(impedance);
    settings.append_child("nativeformat").text().set(nativeFormat);
    settings.append_child("fastrecovery").text().set(fastRecovery);
    settings.append_child("tmsblanking").text().set(tmsBlanking);
    settings.append_child("spo2").text().set(spo2);
    if (fallbackNetCode >= 0) {
        settings.append_child("fallbacknetcode").text().set(fallbackNetCode);
    }
    settings.append_child("physioaligndelayms").text().set(physioAlignDelayMs);
    if (remotePort) {
        settings.append_child("remoteport").text().set(remotePort);
    }
    if (systemDelayMs) {
        settings.append_child("systemdelayms").text().set(*systemDelayMs);
    }

    if (!doc.save_file(filename.c_str())) {
        throw ConfigError("Could not write to config file: " + filename);
    }
}

} // namespace egiamp
