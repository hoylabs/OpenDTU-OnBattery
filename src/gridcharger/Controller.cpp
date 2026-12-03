// SPDX-License-Identifier: GPL-2.0-or-later

#include <gridcharger/Controller.h>
#include <gridcharger/DummyStats.h>
#include <gridcharger/huawei/Provider.h>
#include <gridcharger/trucki/Provider.h>
#include <battery/Controller.h>
#include <powermeter/Controller.h>
#include <PowerLimiter.h>
#include <Configuration.h>
#include <MqttSettings.h>
#include <LogHelper.h>

#undef TAG
static const char* TAG = "gridCharger";
static const char* SUBTAG = "Controller";

GridChargers::Controller GridCharger;

namespace GridChargers {

void Controller::init(Scheduler& scheduler)
{
    scheduler.addTask(_loopTask);
    _loopTask.setCallback(std::bind(&Controller::loop, this));
    _loopTask.setIterations(TASK_FOREVER);
    _loopTask.enable();

    this->updateSettings();
}

void Controller::updateSettings()
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (_upProvider) {
        _upProvider->deinit();
        _upProvider = nullptr;
    }

    _emergencyCharging = EmergencyCharging::Inactive;
    _autoPowerEnabledCounter = 0;
    _lastPowerMeterUpdateMillis = 0;
    _autoPowerBlockedForMillis = 0;

    auto const& config = Configuration.get();
    if (!config.GridCharger.Enabled) { return; }

    switch (config.GridCharger.Provider) {
        case GridChargerProviderType::HUAWEI:
            _upProvider = std::make_unique<::GridChargers::Huawei::Provider>();
            break;
        case GridChargerProviderType::TRUCKI:
            _upProvider = std::make_unique<::GridChargers::Trucki::Provider>();
            break;
        default:
            DTU_LOGW("Unknown provider: %d\r\n", config.GridCharger.Provider);
            return;
    }

    if (!_upProvider->init()) { _upProvider = nullptr; }
}

void Controller::loop()
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upProvider) { return; }

    _upProvider->loop();

    powerControlLoop();

    _upProvider->getStats()->mqttLoop();
}

void Controller::powerControlLoop()
{
    if (emergencyControl()) { return; }
    autoPowerControl();
}

void Controller::blockAutoPower(uint32_t duration)
{
    _autoPowerBlockedSinceMillis = millis();
    _autoPowerBlockedForMillis = duration;
}

// the battery may accept less at any time, e.g., if other sources (solar
// chargers) charge it more. new (higher) targets wait for the output to
// settle, but if the battery current exceeds its limit, the target is
// lowered by the excess immediately. only the battery current is used
// here: the charger's output current is polled less often, it lags behind
// while the charger ramps up. waiting for the charger to react before
// lowering again avoids lowering by the same excess twice.
// returns true if the target was lowered.
bool Controller::limitToBatteryChargeCurrent()
{
    auto& provider = *_upProvider;

    float excessCurrent = Battery.getStats()->getChargeCurrent() - Battery.getChargeCurrentLimit();
    if (excessCurrent < 0.5f) { return false; }
    if (millis() - _lastChargeCurrentLimitingMillis < ChargeCurrentLimitingIntervalMillis) { return false; }
    _lastChargeCurrentLimitingMillis = millis();

    float targetPower = provider.getTargetPower();
    if (targetPower <= 0) { return false; }

    float newTargetPower = std::max(0.0f, targetPower - provider.convertCurrentToPower(excessCurrent));
    DTU_LOGD("Battery current exceeds its limit by %.1f A, lowering power to %.0f W",
            excessCurrent, newTargetPower);
    provider.setTargetPower(newTargetPower);
    return true;
}

// returns true if emergency charging took over, i.e., automatic power control must not run.
bool Controller::emergencyControl()
{
    auto const& config = Configuration.get();
    auto& provider = *_upProvider;

    // ***********************
    // Emergency charge
    // ***********************
    bool chargingRequested = config.GridCharger.EmergencyChargeEnabled
        && Battery.getStats()->getImmediateChargingRequest();

    // a request that returns while we are still ramping down restarts emergency charging
    if (_emergencyCharging != EmergencyCharging::Active && chargingRequested) {
        if (!provider.isEmergencyDataValid()) {
            // TODO(schlimmchen): if this situation actually occurs, this message
            // will be printed with high frequency for a prolonged time. how can
            // we deal with that?
            DTU_LOGW("Cannot perform emergency charging while critical charger values are unknown");
            // do not keep sending a target that was set before the values became outdated
            if (provider.getTargetPower() > 0) { provider.setTargetPower(0); }
            return true;
        }

        DTU_LOGI("Emergency charge requested");
        _emergencyCharging = EmergencyCharging::Active;
        provider.setEmergencyCharging(true);
        _oLastEmergencyUpdateMillis = std::nullopt;
    }

    if (_emergencyCharging == EmergencyCharging::Active && chargingRequested) {
        if (!provider.isEmergencyDataValid()) {
            // the charger cannot be controlled based on outdated values.
            // recalculate the setpoint as soon as they are valid again.
            if (provider.getTargetPower() > 0) {
                DTU_LOGW("Pausing emergency charging while critical charger values are outdated");
                provider.setTargetPower(0);
            }
            _oLastEmergencyUpdateMillis = std::nullopt;
            return true;
        }

        // Do not let automatic power control override the emergency setpoint.
        // The charge current limit and the charging current of other sources
        // change over time, so the setpoint is updated periodically.
        if (_oLastEmergencyUpdateMillis && millis() - *_oLastEmergencyUpdateMillis < provider.getSettleMillis()) {
            // a reduction needs time to take effect as well
            if (limitToBatteryChargeCurrent()) { _oLastEmergencyUpdateMillis = millis(); }
            return true;
        }
        _oLastEmergencyUpdateMillis = millis();

        float power = std::max(0.0f, std::min(provider.getMaxPower(), getPermissiblePower()));
        DTU_LOGD("Emergency charge with %.0f W (max %.0f W)", power, provider.getMaxPower());
        provider.setTargetPower(power);
        return true;
    }

    if (_emergencyCharging != EmergencyCharging::Inactive) {
        // Battery request has changed. Set power to 0, wait for the charger to respond and then clear state
        // TODO(schlimmchen): this is repeated very often for up to (polling interval) seconds. maybe
        // trigger sending request for data immediately? otherwise implement a backoff instead.
        _emergencyCharging = EmergencyCharging::Stopping;
        provider.setTargetPower(0);
        // outdated values cannot confirm the ramp-down, e.g., the Huawei
        // provider keeps the last output current while unreachable.
        if (!provider.isEmergencyDataValid() || provider.getOutputCurrent().value_or(0) < 1) {
            DTU_LOGI("Emergency charge finished");
            _emergencyCharging = EmergencyCharging::Inactive;
            provider.setEmergencyCharging(false);
        }
        return true;
    }

    return false;
}

void Controller::autoPowerControl()
{
    auto const& config = Configuration.get();
    auto& provider = *_upProvider;

    // ***********************
    // Automatic power control
    // ***********************
    if (!config.GridCharger.AutoPowerEnabled || !provider.isAutoPowerAllowed()) {
        // the charger is controlled otherwise, do not report a stale target
        if (provider.getTargetPower() > 0) { provider.setTargetPower(0); }
        return;
    }

    // check the data before the stabilization delay below, so a request
    // based on outdated values is reset immediately.
    if (!provider.isDataValid()) {
        if (provider.getTargetPower() > 0) { provider.setTargetPower(0); }
        if (millis() - _autoPowerBlockedSinceMillis < _autoPowerBlockedForMillis) { return; }
        DTU_LOGW("Cannot perform auto power control while critical charger values are unknown or outdated");
        blockAutoPower(1000);
        return;
    }

    // e.g., the Trucki refuses to charge while the battery is full
    if (provider.getMaxPower() <= 0) {
        if (provider.getTargetPower() > 0) { provider.setTargetPower(0); }
        return;
    }

    // We may have set a value recently and still wait for output stabilization
    bool settling = millis() - _autoPowerBlockedSinceMillis < _autoPowerBlockedForMillis;

    // an active inverter takes precedence over the stabilization delay
    if (PowerLimiter.isGovernedBatteryPoweredInverterProducing()) {
        if (provider.getTargetPower() > 0 || !settling) {
            if (provider.getTargetPower() > 0) { DTU_LOGI("Inverter is active, disable charger"); }
            provider.setTargetPower(0);
            // Don't run auto mode for a second now. Otherwise we may send too much over the CAN bus
            blockAutoPower(1000);
        }
        return;
    }

    // the reduction needs time to take effect, a calculation based on the
    // output measured before it would replace it with a higher target.
    if (limitToBatteryChargeCurrent()) {
        blockAutoPower(provider.getSettleMillis());
        return;
    }

    if (settling) { return; }

    if (provider.isAutoPowerResumable()) {
        _autoPowerEnabledCounter = 10;
    }

    // only act on new power meter values while enabled
    // compare for equality only, as the timestamp wraps around after 49.7 days
    if (PowerMeter.getLastUpdate() == _lastPowerMeterUpdateMillis || _autoPowerEnabledCounter == 0) {
        return;
    }
    _lastPowerMeterUpdateMillis = PowerMeter.getLastUpdate();

    // grid power diff will be (close to) zero if the power meter value
    // reads what the user specified as the target power consumption.
    float gridPowerDiff = config.GridCharger.AutoPowerTargetPowerConsumption - round(PowerMeter.getPowerTotal());

    // target power is the current power adjusted for the difference to the desired grid power
    float power = *provider.getPower();
    float newTargetPower = power + provider.convertGridPowerDelta(gridPowerDiff);

    DTU_LOGD("grid diff: %.0f W, current power: %.1f W, new target: %.0f W",
            gridPowerDiff, power, newTargetPower);

    // Check whether the battery SoC limit setting is enabled
    if (config.Battery.Enabled && config.GridCharger.AutoPowerBatterySoCLimitsEnabled) {
        uint8_t batterySoC = Battery.getStats()->getSoC();
        // Sets power limit to 0 if the BMS reported SoC reaches or exceeds the user configured value
        if (batterySoC >= config.GridCharger.AutoPowerStopBatterySoCThreshold) {
            newTargetPower = 0;
            DTU_LOGD("Current battery SoC %i reached stop threshold %i, so new target is 0 W",
                    batterySoC, config.GridCharger.AutoPowerStopBatterySoCThreshold);
        }
    }

    float maxPower = provider.getMaxPower();
    if (newTargetPower < provider.getMinPower() || maxPower <= 0) {
        // requested power is below minimum or the charger refuses to charge
        provider.setTargetPower(0);
        return;
    }

    // Check if the power has dropped below the lower limit (i.e. the battery is full)
    // and if the charger should be turned off. Also we use a simple counter mechanism here to be able
    // to ramp up from zero power when starting up
    if (power < provider.getMinPower()) {
        if (--_autoPowerEnabledCounter == 0) {
            DTU_LOGI("Power and voltage limit reached. Disabling automatic power control.");
            provider.setTargetPower(0);
            return;
        }
    } else {
        _autoPowerEnabledCounter = 10;
    }

    newTargetPower = std::min(newTargetPower, maxPower);

    float permissiblePower = getPermissiblePower();
    DTU_LOGD("Setting power to %.0f W. This is the lower value of "
            "calculated %.0f W and BMS permissible %.0f W",
            std::min(newTargetPower, permissiblePower), newTargetPower, permissiblePower);

    provider.setTargetPower(std::max(0.0f, std::min(newTargetPower, permissiblePower)));

    // Don't run auto mode some time to allow for output stabilization after issuing a new value
    blockAutoPower(provider.getSettleMillis());
}

float Controller::getPermissiblePower() const
{
    // battery current limit - current from other sources, e.g. Victron MPPT charger.
    // the charger's output current is polled less often than the battery
    // current. while the charger ramps down, the difference can be negative,
    // which would permit more than the battery limit. other sources do not
    // discharge the battery while the charger is active, as the DPL blocks
    // battery-powered inverters then.
    float outputCurrent = _upProvider->getOutputCurrent().value_or(0);
    float otherCurrent = std::max(0.0f, Battery.getStats()->getChargeCurrent() - outputCurrent);
    float permissibleCurrent = Battery.getChargeCurrentLimit() - otherCurrent;
    return _upProvider->convertCurrentToPower(std::max(0.0f, permissibleCurrent));
}

template<typename T>
T* Controller::getProvider() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_upProvider) return nullptr;
    return static_cast<T*>(_upProvider.get());
}

bool Controller::getAutoPowerStatus() const
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upProvider) { return false; }

    // a charger that still draws power after its target dropped to 0 counts as
    // active, so battery-powered inverters do not start while it ramps down.
    return _upProvider->getTargetPower() > 0
        || ((_upProvider->isAutoPowerAllowed() || _emergencyCharging != EmergencyCharging::Inactive)
            && _upProvider->isEmergencyDataValid()
            && _upProvider->isOutputActive());
}

std::shared_ptr<Stats const> Controller::getStats() const
{
    std::lock_guard<std::mutex> lock(_mutex);

    if (!_upProvider) {
        static auto sspDummyStats = std::make_shared<DummyStats>();
        return sspDummyStats;
    }

    return _upProvider->getStats();
}

// Template instantiations
template GridChargers::Huawei::Provider* Controller::getProvider<GridChargers::Huawei::Provider>() const;

} // namespace GridChargers
