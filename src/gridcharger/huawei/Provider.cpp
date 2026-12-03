// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Copyright (C) 2023 Malte Schmidt and others
 */
#include <gridcharger/huawei/Provider.h>
#include <gridcharger/huawei/MCP2515.h>
#include <gridcharger/huawei/TWAI.h>
#include <Configuration.h>
#include <LogHelper.h>
#include <MqttSettings.h>
#include <Utils.h>

#undef TAG
static const char* TAG = "gridCharger";
static const char* SUBTAG = "Huawei";

#include <functional>
#include <algorithm>

namespace GridChargers::Huawei {

// Wait time/current before shuting down the PSU / charger
// This is set to allow the fan to run for some time
#define HUAWEI_AUTO_MODE_SHUTDOWN_DELAY 60000
#define HUAWEI_AUTO_MODE_SHUTDOWN_CURRENT 0.75

bool Provider::init()
{
    DTU_LOGI("Initialize Huawei AC charger interface...");

    _upHardwareInterface.reset(nullptr);

    auto const& config = Configuration.get();

    switch (config.GridCharger.Can.HardwareInterface) {
        case GridChargerHardwareInterface::MCP2515:
            _upHardwareInterface = std::make_unique<MCP2515>();
            break;
        case GridChargerHardwareInterface::TWAI:
            _upHardwareInterface = std::make_unique<TWAI>();
            break;
        default:
            DTU_LOGE("Unknown hardware interface setting %d", config.GridCharger.Can.HardwareInterface);
            return false;
            break;
    }

    if (!_upHardwareInterface->init()) {
        DTU_LOGE("Error initializing hardware interface");
        _upHardwareInterface.reset(nullptr);
        return false;
    };

    auto const& pin = PinMapping.get();
    if (pin.huawei_power > GPIO_NUM_NC) {
        _huaweiPower = pin.huawei_power;
        pinMode(_huaweiPower, OUTPUT);
        disableOutput();
    }

    _mode = HUAWEI_MODE_AUTO_EXT;
    if (config.GridCharger.AutoPowerEnabled) {
        _mode = HUAWEI_MODE_AUTO_INT;
    }

    updateModeDataPoint();

    subscribeTopics();

    DTU_LOGI("Hardware Interface initialized successfully");
    return true;
}

void Provider::deinit()
{
    std::lock_guard<std::mutex> lock(_mutex);

    _upHardwareInterface.reset(nullptr);
    unsubscribeTopics();
}

void Provider::enableOutput()
{
    if (_oOutputEnabled.value_or(false)) { return; }

    _setProduction(true);
    _oOutputEnabled = true;

    if (_huaweiPower <= GPIO_NUM_NC) { return; }
    digitalWrite(_huaweiPower, 0);
}

void Provider::disableOutput()
{
    if (!_oOutputEnabled.value_or(true)) { return; }

    _setProduction(false);
    _oOutputEnabled = false;

    if (_huaweiPower <= GPIO_NUM_NC) { return; }
    digitalWrite(_huaweiPower, 1);
}

void Provider::subscribeTopics()
{
    String const& prefix = MqttSettings.getPrefix();

    auto subscribe = [&prefix, this](char const* subTopic, Topic t) {
        String fullTopic(prefix + _cmdtopic.data() + subTopic);
        MqttSettings.subscribe(fullTopic.c_str(), 0,
                std::bind(&Provider::onMqttMessage, this, t,
                    std::placeholders::_1, std::placeholders::_2,
                    std::placeholders::_3, std::placeholders::_4));
    };

    for (auto const& s : _subscriptions) {
        subscribe(s.first.data(), s.second);
    }
}

void Provider::unsubscribeTopics()
{
    String const prefix = MqttSettings.getPrefix() + _cmdtopic.data();
    for (auto const& s : _subscriptions) {
        MqttSettings.unsubscribe(prefix + s.first.data());
    }
}

void Provider::loop()
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upHardwareInterface) { return; }

    auto const& config = Configuration.get();

    if (!config.GridCharger.Enabled) {
        return;
    }

    auto upNewData = _upHardwareInterface->getCurrentData();
    if (upNewData) {
        _dataPoints.updateFrom(*upNewData);
        _stats->updateFrom(*upNewData);
    }

    auto oOutputCurrent = _dataPoints.get<DataPointLabel::OutputCurrent>();

    // Internal PSU power pin (slot detect) control. the last output current
    // is kept while the PSU is unreachable, it must not keep the output enabled.
    if (isDataValid() && oOutputCurrent && *oOutputCurrent > HUAWEI_AUTO_MODE_SHUTDOWN_CURRENT) {
        _outputCurrentOnSinceMillis = millis();
    }

    if (!_emergencyCharging &&
            millis() - _outputCurrentOnSinceMillis > HUAWEI_AUTO_MODE_SHUTDOWN_DELAY &&
            (_mode == HUAWEI_MODE_AUTO_EXT || _mode == HUAWEI_MODE_AUTO_INT)) {
        disableOutput();
    }

    // Set voltage limit in periodic intervals if we're in auto mode or if emergency battery charge is requested.
    if ((_mode == HUAWEI_MODE_AUTO_INT || _emergencyCharging) &&
            (!_oLastAutoModePeriodicIntMillis || millis() - *_oLastAutoModePeriodicIntMillis > 60000)) {
        DTU_LOGI("Periodically setting voltage limit: %f", config.GridCharger.AutoPowerVoltageLimit);
        _setParameter(config.GridCharger.AutoPowerVoltageLimit, HardwareInterface::Setting::OnlineVoltage);
        _oLastAutoModePeriodicIntMillis = millis();
    }
}

bool Provider::isDataValid() const
{
    // the hardware interface keeps the last values if the PSU stops responding
    // on the CAN bus, but reports it as unreachable after a timeout.
    return _dataPoints.get<DataPointLabel::Reachable>().value_or(false)
        && _dataPoints.get<DataPointLabel::OutputVoltage>().value_or(0) > 0
        && _dataPoints.get<DataPointLabel::OutputPower>()
        && _dataPoints.get<DataPointLabel::OutputCurrent>();
}

float Provider::getMinPower() const
{
    return Configuration.get().GridCharger.AutoPowerLowerPowerLimit;
}

float Provider::getMaxPower() const
{
    return Configuration.get().GridCharger.AutoPowerUpperPowerLimit;
}

float Provider::convertGridPowerDelta(float gridPowerDelta) const
{
    // the limits and targets refer to the output power
    auto oEfficiency = _dataPoints.get<DataPointLabel::Efficiency>();
    auto efficiency = oEfficiency ? (*oEfficiency > 50 ? *oEfficiency / 100 : 1.0) : 1.0;
    return gridPowerDelta * efficiency;
}

float Provider::convertCurrentToPower(float current) const
{
    return current * _dataPoints.get<DataPointLabel::OutputVoltage>().value_or(0);
}

bool Provider::isAutoPowerResumable() const
{
    auto oOutputVoltage = _dataPoints.get<DataPointLabel::OutputVoltage>();
    return oOutputVoltage && *oOutputVoltage < Configuration.get().GridCharger.AutoPowerEnableVoltageLimit;
}

void Provider::setEmergencyCharging(bool active)
{
    std::lock_guard<std::mutex> lock(_mutex);

    _emergencyCharging = active;

    if (active) {
        // The PSU must deliver power regardless of the mode. forget the cached
        // state, as a production-off command via MQTT does not update it.
        _oOutputEnabled = std::nullopt;
        enableOutput();
        _outputCurrentOnSinceMillis = millis();
        return;
    }

    // switching off was deferred while emergency charging
    if (_mode == HUAWEI_MODE_OFF) { disableOutput(); }
}

void Provider::applyTargetPower(float power)
{
    std::lock_guard<std::mutex> lock(_mutex);

    auto oOutputVoltage = _dataPoints.get<DataPointLabel::OutputVoltage>();
    float outputCurrent = (oOutputVoltage && *oOutputVoltage > 0) ? power / *oOutputVoltage : 0;
    outputCurrent = std::min(outputCurrent, MAX_ONLINE_CURRENT);

    DTU_LOGD("Setting output current to %.2f A", outputCurrent);
    _setParameter(outputCurrent, HardwareInterface::Setting::OnlineCurrent);
}

void Provider::setFan(bool online, bool fullSpeed)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upHardwareInterface) { return; }

    using Setting = HardwareInterface::Setting;
    auto setting = online ? Setting::FanOnlineFullSpeed : Setting::FanOfflineFullSpeed;
    _upHardwareInterface->setParameter(setting, fullSpeed ? 1 : 0);
}

void Provider::_setProduction(bool enable) const
{
    auto setting = HardwareInterface::Setting::ProductionDisable;
    _upHardwareInterface->setParameter(setting, enable ? 0 : 1);
}

void Provider::setProduction(bool enable)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upHardwareInterface) { return; }
    _setProduction(enable);
}

void Provider::setParameter(float val, HardwareInterface::Setting setting)
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (_mode == HUAWEI_MODE_AUTO_INT &&
        setting != HardwareInterface::Setting::OfflineVoltage &&
        setting != HardwareInterface::Setting::OfflineCurrent) { return; }

    // set pollFeedback to true only if we're setting a value because of a
    // request from the UI or MQTT. otherwise, we'll wait for the next
    // interval to get the new value.
    _setParameter(val, setting, true/*pollFeedback*/);
}

void Provider::_setParameter(float val, HardwareInterface::Setting setting, bool pollFeedback)
{
    // NOTE: the mutex is locked by any method calling this private method

    if (!_upHardwareInterface) { return; }

    if (val < 0) {
        DTU_LOGE("Tried to set voltage/current to negative value %.2f", val);
        return;
    }

    using Setting = HardwareInterface::Setting;

    // Start PSU if needed
    if (val > HUAWEI_AUTO_MODE_SHUTDOWN_CURRENT &&
            setting == Setting::OnlineCurrent &&
            (_mode == HUAWEI_MODE_AUTO_EXT || _mode == HUAWEI_MODE_AUTO_INT)) {
        enableOutput();
        _outputCurrentOnSinceMillis = millis();
    }

    _upHardwareInterface->setParameter(setting, val, pollFeedback);
}

void Provider::updateModeDataPoint() const
{
    // the stats publish the mode, but otherwise only receive the data read
    // from the charger, which does not include the mode.
    DataPointContainer dataPoints;
    dataPoints.add<DataPointLabel::Mode>(_mode, true);
    _stats->updateFrom(dataPoints);
}

void Provider::setMode(uint8_t mode) {
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upHardwareInterface) { return; }

    auto const& config = Configuration.get();

    if (mode == HUAWEI_MODE_AUTO_INT && !config.GridCharger.AutoPowerEnabled ) {
        DTU_LOGW("Trying to set mode to internal automatic power control "
                "without being enabled in the UI. Ignoring command.");
        return;
    }

    // must be checked before the mode changes, otherwise the current
    // set by the automatic power control would remain when switching
    // to mode ON or OFF.
    // under emergency control the current stays until the emergency request ends.
    if (_mode == HUAWEI_MODE_AUTO_INT && mode != HUAWEI_MODE_AUTO_INT && !_emergencyCharging) {
        _setParameter(0, HardwareInterface::Setting::OnlineCurrent);
    }

    // while emergency charging, the output is disabled once it has ended
    if (mode == HUAWEI_MODE_OFF && !_emergencyCharging) {
        disableOutput();
    }
    if (mode == HUAWEI_MODE_ON) {
        enableOutput();
    }

    if (mode <= HUAWEI_MODE_AUTO_INT) {
        _mode = mode;
        updateModeDataPoint();
    }
}

void Provider::onMqttMessage(Topic enumTopic,
        const espMqttClientTypes::MessageProperties& properties,
        const char* topic, const uint8_t* payload, size_t len)
{
    std::string strValue(reinterpret_cast<const char*>(payload), len);
    auto parsed = Utils::getFromString<float>(strValue.c_str(), true);
    if (!parsed) {
        DTU_LOGE("Huawei MQTT handler: cannot parse payload of topic '%s' as float: %s",
                topic, strValue.c_str());
        return;
    }
    float payload_val = *parsed;

    using Setting = HardwareInterface::Setting;

    auto validateAndSetParameter = [this, payload_val](float min, float max,
            Setting setting, const char* paramName, const char* unit) -> bool {
        if (payload_val < min || payload_val > max) {
            DTU_LOGE("Invalid %s %.2f %s (valid range: %.2f-%.2f %s)",
                paramName, payload_val, unit, min, max, unit);
            return false;
        }
        DTU_LOGI("Limit %s: %.2f %s", paramName, payload_val, unit);
        setParameter(payload_val, setting);
        return true;
    };

    switch (enumTopic) {
        case Topic::LimitOnlineVoltage:
            validateAndSetParameter(MIN_ONLINE_VOLTAGE, MAX_ONLINE_VOLTAGE,
                Setting::OnlineVoltage, "online voltage", "V");
            break;

        case Topic::LimitOfflineVoltage:
            validateAndSetParameter(MIN_OFFLINE_VOLTAGE, MAX_OFFLINE_VOLTAGE,
                Setting::OfflineVoltage, "offline voltage", "V");
            break;

        case Topic::LimitOnlineCurrent:
            validateAndSetParameter(MIN_ONLINE_CURRENT, MAX_ONLINE_CURRENT,
                Setting::OnlineCurrent, "online current", "A");
            break;

        case Topic::LimitOfflineCurrent:
            validateAndSetParameter(MIN_OFFLINE_CURRENT, MAX_OFFLINE_CURRENT,
                Setting::OfflineCurrent, "offline current", "A");
            break;

        case Topic::Mode:
            switch (static_cast<int>(payload_val)) {
                case 3:
                    DTU_LOGI("Received MQTT msg. New mode: Full internal control");
                    setMode(HUAWEI_MODE_AUTO_INT);
                    break;

                case 2:
                    DTU_LOGI("Received MQTT msg. New mode: Internal on/off control, external power limit");
                    setMode(HUAWEI_MODE_AUTO_EXT);
                    break;

                case 1:
                    DTU_LOGI("Received MQTT msg. New mode: Turned ON");
                    setMode(HUAWEI_MODE_ON);
                    break;

                case 0:
                    DTU_LOGI("Received MQTT msg. New mode: Turned OFF");
                    setMode(HUAWEI_MODE_OFF);
                    break;

                default:
                    DTU_LOGE("Invalid mode %.0f", payload_val);
                    break;
            }
            break;

        case Topic::Production:
        {
            bool enable = payload_val > 0;
            DTU_LOGI("Production to be %sabled", (enable?"en":"dis"));
            setProduction(enable);
            break;
        }

        case Topic::LimitInputCurrent:
            validateAndSetParameter(MIN_INPUT_CURRENT_LIMIT, MAX_INPUT_CURRENT_LIMIT,
                Setting::InputCurrentLimit, "input current", "A");
            break;

        case Topic::FanOnlineFullSpeed:
        case Topic::FanOfflineFullSpeed:
        {
            bool online = (Topic::FanOnlineFullSpeed == enumTopic);
            bool fullSpeed = payload_val > 0;
            setFan(online, fullSpeed);
            break;
        }
    }
}

} // namespace GridChargers::Huawei
