// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>
#include <gridcharger/Stats.h>

namespace GridChargers {

// providers only talk to their device. emergency charging and automatic
// power control are implemented once by the Controller.
class Provider {
public:
    virtual ~Provider() = default;
    virtual bool init() = 0;
    virtual void deinit() = 0;
    virtual void loop() = 0;

    virtual std::shared_ptr<Stats> getStats() const = 0;

    // false while the charger is controlled manually or externally
    virtual bool isAutoPowerAllowed() const { return true; }

    // true if all values required for power control are known
    virtual bool isDataValid() const = 0;

    // true if the values required for emergency charging are known. these
    // are fewer than for power control, which also needs the minimum power.
    virtual bool isEmergencyDataValid() const { return isDataValid(); }

    // true while the charger delivers power, regardless of its target
    virtual bool isOutputActive() const { return getOutputCurrent().value_or(0) >= 1; }

    // the power the limits and targets refer to
    virtual std::optional<float> getPower() const = 0;
    virtual float getMinPower() const = 0;
    virtual float getMaxPower() const = 0;

    // the change of power required to change the grid power by the given value
    virtual float convertGridPowerDelta(float gridPowerDelta) const { return gridPowerDelta; }

    virtual std::optional<float> getOutputCurrent() const = 0;

    // the power at which the charger outputs the given current
    virtual float convertCurrentToPower(float current) const = 0;

    // true if automatic power control shall be (re-)enabled after the
    // charger could not draw its minimum power, i.e., the battery was full
    virtual bool isAutoPowerResumable() const = 0;

    // emergency charging overrides the charger's mode of operation
    virtual void setEmergencyCharging(bool active) { }

    // time to wait for the output to stabilize after a new target power
    virtual uint32_t getSettleMillis() const = 0;

    void setTargetPower(float power)
    {
        _targetPower = power;
        applyTargetPower(power);
    }
    float getTargetPower() const { return _targetPower; }

protected:
    virtual void applyTargetPower(float power) = 0;

private:
    float _targetPower = 0;
};

} // namespace GridChargers
