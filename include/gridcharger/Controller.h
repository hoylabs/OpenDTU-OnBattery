// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <TaskSchedulerDeclarations.h>
#include <gridcharger/Provider.h>

namespace GridChargers {

class Controller {
public:
    void init(Scheduler&);
    void updateSettings();

    std::shared_ptr<Stats const> getStats() const;
    bool getAutoPowerStatus() const;

    // Simple template method for provider-specific access
    template<typename T>
    T* getProvider() const;

private:
    void loop();
    void powerControlLoop();
    bool emergencyControl();
    void autoPowerControl();
    bool limitToBatteryChargeCurrent();
    void blockAutoPower(uint32_t duration);
    float getPermissiblePower() const;

    Task _loopTask;
    mutable std::mutex _mutex;
    std::unique_ptr<Provider> _upProvider = nullptr;

    enum class EmergencyCharging { Inactive, Active, Stopping };
    EmergencyCharging _emergencyCharging = EmergencyCharging::Inactive;
    std::optional<uint32_t> _oLastEmergencyUpdateMillis;

    // automatic power control stays enabled while this counter is above zero.
    // it is decremented while the charger cannot draw its minimum power, as
    // this indicates a full battery, and reset once the voltage dropped.
    uint8_t _autoPowerEnabledCounter = 0;

    uint32_t _lastPowerMeterUpdateMillis = 0;
    uint32_t _autoPowerBlockedSinceMillis = 0;
    uint32_t _autoPowerBlockedForMillis = 0;
    uint32_t _lastChargeCurrentLimitingMillis = 0;
    static constexpr uint32_t ChargeCurrentLimitingIntervalMillis = 5000;
};

} // namespace GridChargers

extern GridChargers::Controller GridCharger;
