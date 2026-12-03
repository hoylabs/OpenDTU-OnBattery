// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <gridcharger/Provider.h>
#include <gridcharger/huawei/HardwareInterface.h>
#include <gridcharger/huawei/DataPoints.h>
#include <gridcharger/huawei/Stats.h>
#include <espMqttClient.h>
#include <frozen/map.h>
#include <frozen/string.h>
#include <deque>
#include <functional>
#include <mutex>

namespace GridChargers::Huawei {

// Modes of operation
#define HUAWEI_MODE_OFF 0
#define HUAWEI_MODE_ON 1
#define HUAWEI_MODE_AUTO_EXT 2
#define HUAWEI_MODE_AUTO_INT 3

class Provider : public ::GridChargers::Provider {
public:
    bool init() final;
    void deinit() final;
    void loop() final;

    std::shared_ptr<::GridChargers::Stats> getStats() const final { return _stats; }

    bool isAutoPowerAllowed() const final { return _mode == HUAWEI_MODE_AUTO_INT; }
    bool isDataValid() const final;
    std::optional<float> getPower() const final { return _dataPoints.get<DataPointLabel::OutputPower>(); }
    float getMinPower() const final;
    float getMaxPower() const final;
    float convertGridPowerDelta(float gridPowerDelta) const final;
    std::optional<float> getOutputCurrent() const final { return _dataPoints.get<DataPointLabel::OutputCurrent>(); }
    float convertCurrentToPower(float current) const final;
    bool isAutoPowerResumable() const final;
    void setEmergencyCharging(bool active) final;
    // the new power shows in the power meter about 5 s after the command: the
    // PSU takes the command, ramps and the meter follows. waiting less makes the
    // controller act on a reading that does not include its last command, which
    // makes the output oscillate between about 160 W and 510 W.
    uint32_t getSettleMillis() const final { return 4 * HardwareInterface::DataRequestIntervalMillis; }

    void setProduction(bool enable);
    void setParameter(float val, HardwareInterface::Setting setting);

    // determined through trial and error (voltage limits, R4850G2)
    // and some educated guessing (current limits, no R4875 at hand)
    static constexpr float MIN_ONLINE_VOLTAGE = 41.0f;
    static constexpr float MAX_ONLINE_VOLTAGE = 58.6f;
    static constexpr float MIN_ONLINE_CURRENT = 0.0f;
    static constexpr float MAX_ONLINE_CURRENT = 84.0f;
    static constexpr float MIN_OFFLINE_VOLTAGE = 48.0f;
    static constexpr float MAX_OFFLINE_VOLTAGE = 58.4f;
    static constexpr float MIN_OFFLINE_CURRENT = 0.0f;
    static constexpr float MAX_OFFLINE_CURRENT = 84.0f;
    static constexpr float MIN_INPUT_CURRENT_LIMIT = 0.0f;
    static constexpr float MAX_INPUT_CURRENT_LIMIT = 40.0f;

protected:
    void applyTargetPower(float power) final;

private:
    void _setParameter(float val, HardwareInterface::Setting setting, bool pollFeedback = false);
    void _setProduction(bool enable) const;

    void setFan(bool online, bool fullSpeed);
    void setMode(uint8_t mode);
    void updateModeDataPoint() const;

    // these control the pin named "power", which in turn is supposed to control
    // a relay (or similar) to enable or disable the PSU using it's slot detect
    // pins.
    void enableOutput();
    void disableOutput();
    gpio_num_t _huaweiPower;

    std::unique_ptr<HardwareInterface> _upHardwareInterface;

    std::mutex _mutex;
    std::optional<bool> _oOutputEnabled;
    // written by MQTT commands under the mutex, read by the controller without
    std::atomic<uint8_t> _mode { HUAWEI_MODE_AUTO_EXT };
    bool _emergencyCharging = false;

    DataPointContainer _dataPoints;
    std::shared_ptr<Stats> _stats = std::make_shared<Stats>();

    uint32_t _outputCurrentOnSinceMillis = 0;     // Timestamp since when the PSU was idle at zero amps
    std::optional<uint32_t> _oLastAutoModePeriodicIntMillis; // When the output voltage was last set in automatic mode

    enum class Topic : unsigned {
        LimitOnlineVoltage,
        LimitOnlineCurrent,
        LimitOfflineVoltage,
        LimitOfflineCurrent,
        LimitInputCurrent,
        Mode,
        Production,
        FanOnlineFullSpeed,
        FanOfflineFullSpeed
    };

    void subscribeTopics();
    static void unsubscribeTopics();

    static constexpr frozen::string _cmdtopic = "huawei/cmd/";
    static constexpr frozen::map<frozen::string, Topic, 9> _subscriptions = {
        { "limit_online_voltage",   Topic::LimitOnlineVoltage },
        { "limit_online_current",   Topic::LimitOnlineCurrent },
        { "limit_offline_voltage",  Topic::LimitOfflineVoltage },
        { "limit_offline_current",  Topic::LimitOfflineCurrent },
        { "limit_input_current",    Topic::LimitInputCurrent },
        { "mode",                   Topic::Mode },
        { "production",             Topic::Production },
        { "fan_online_full_speed",  Topic::FanOnlineFullSpeed },
        { "fan_offline_full_speed", Topic::FanOfflineFullSpeed },
    };

    void onMqttMessage(Topic enumTopic,
            const espMqttClientTypes::MessageProperties& properties,
            const char* topic, const uint8_t* payload, size_t len);
};


} // namespace GridChargers::Huawei
