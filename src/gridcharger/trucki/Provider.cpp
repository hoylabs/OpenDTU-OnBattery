// SPDX-License-Identifier: GPL-2.0-or-later

#include <gridcharger/trucki/Provider.h>
#include <gridcharger/trucki/DataPoints.h>
#include <Utils.h>
#include <WiFiUdp.h>
#include <LogHelper.h>

#undef TAG
static const char* TAG = "gridCharger";
static const char* SUBTAG = "Trucki";

static constexpr unsigned int udpPort = 4211;  // trucki T2xG port
static WiFiUDP TruckiUdp;

namespace GridChargers::Trucki {

bool Provider::init()
{
    DTU_LOGI("Initialize Trucki AC charger interface...");

    auto const& config = Configuration.get();
    auto const& ipAddress = IPAddress(config.GridCharger.Trucki.IpAddress);

    if (ipAddress.toString() == "0.0.0.0") {
        DTU_LOGE("Invalid IP address: %s", ipAddress.toString().c_str());
        return false;
    }

    if (!TruckiUdp.begin(udpPort)) {
        DTU_LOGE("Failed to initialize UDP");
        return false;
    }

    _httpRequestConfig = std::make_unique<HttpRequestConfig>();
    strlcpy(_httpRequestConfig->Url, ("http://" + ipAddress.toString() + "/jsonlive").c_str(), sizeof(_httpRequestConfig->Url));
    _httpRequestConfig->Timeout = HTTP_TIMEOUT_MS;
    strlcpy(_httpRequestConfig->HeaderKey, "", sizeof(_httpRequestConfig->HeaderKey));
    strlcpy(_httpRequestConfig->HeaderValue, "", sizeof(_httpRequestConfig->HeaderValue));
    strlcpy(_httpRequestConfig->Username, "admin", sizeof(_httpRequestConfig->Username)); // default username
    strlcpy(_httpRequestConfig->Password, config.GridCharger.Trucki.Password, sizeof(_httpRequestConfig->Password));

    if (strlen(_httpRequestConfig->Password) > 0) {
        _httpRequestConfig->AuthType = HttpRequestConfig::Auth::Basic;
    } else {
        _httpRequestConfig->AuthType = HttpRequestConfig::Auth::None;
    }

    DTU_LOGD("Request URL: %s", _httpRequestConfig->Url);

    _httpGetter = std::make_unique<HttpGetter>(*_httpRequestConfig);
    _httpGetter->addHeader("Accept", "*/*");

    if (!_httpGetter->init()) {
        DTU_LOGE("Initializing HTTP getter failed: %s", _httpGetter->getErrorText());
        _httpGetter = nullptr;
        return false;
    }

    return true;
}

void Provider::deinit()
{
    TruckiUdp.stop();

    _dataPollingTaskDone = false;

    std::unique_lock pollingLock(_dataPollingMutex);
    _stopPollingData = true;
    pollingLock.unlock();

    _dataPollingCv.notify_all();

    if (_dataPollingTaskHandle != nullptr) {
        while (!_dataPollingTaskDone) { delay(10); }
        _dataPollingTaskHandle = nullptr;
    }

    _httpGetter = nullptr;
    _httpRequestConfig = nullptr;
}

void Provider::loop()
{
    sendControlCommandRequest();
    parseControlCommandResponse();

    if (_dataPollingTaskHandle == nullptr) {
        std::unique_lock lock(_dataPollingMutex);
        _stopPollingData = false;
        lock.unlock();

        uint32_t constexpr stackSize = 6144;
        xTaskCreate(dataPollingLoopHelper, "TruckiPolling",
                stackSize, this, 1/*prio*/, &_dataPollingTaskHandle);
    }
}

bool Provider::isDataValid() const
{
    // the minimum power is not needed for emergency charging
    return isEmergencyDataValid() && _dataCurrent.get<DataPointLabel::MinAcPower>();
}

bool Provider::isEmergencyDataValid() const
{
    if (isDataOutdated()) { return false; }

    return getPower()
        && _dataCurrent.get<DataPointLabel::DcVoltage>().value_or(0) > 0
        && _dataCurrent.get<DataPointLabel::DcCurrent>()
        && _dataCurrent.get<DataPointLabel::MaxAcPower>();
}

std::optional<float> Provider::getPower() const
{
    // the AC power drawn from the grid, which is what the power meter sees.
    // the AC power is estimated by the Trucki based on an efficiency curve
    // for Meanwell PSUs. isDataValid() requires it to be up to date.
    return _dataCurrent.get<DataPointLabel::AcPower>();
}

float Provider::getMaxPower() const
{
    // The Trucki refuses to charge while the battery is full or the grid
    // voltage is low. Firmware >= 1.09 reports this state via UDP. Older
    // firmware reports a max AC power of 0 W instead (while the battery is
    // full). The state is ignored once outdated, the max AC power (also
    // polled via HTTP) still applies.
    bool batteryGridStateValid = millis() - _lastBatteryGridStateMillis < DATA_MAX_AGE_MS;
    if (batteryGridStateValid && (_batteryGridState == BATTERY_GRID_STATE_VBAT_FULL
            || _batteryGridState == BATTERY_GRID_STATE_VGRID_LOW_DELAYED
            || _batteryGridState == BATTERY_GRID_STATE_VGRID_LOW)) {
        return 0;
    }

    return _dataCurrent.get<DataPointLabel::MaxAcPower>().value_or(0);
}

float Provider::convertCurrentToPower(float current) const
{
    auto efficiency = _dataCurrent.get<DataPointLabel::Efficiency>().value_or(90) / 100.0f;
    efficiency = efficiency > 0.5f ? efficiency : 0.9f;
    return current * _dataCurrent.get<DataPointLabel::DcVoltage>().value_or(0) / efficiency;
}

void Provider::sendControlCommandRequest()
{
    auto& config = Configuration.get();

    if (!config.GridCharger.AutoPowerEnabled && !config.GridCharger.EmergencyChargeEnabled) {
        return;
    }

    if (millis() - _lastControlCommandRequestMillis < CONTROL_COMMAND_INTERVAL_MS) { return; }

    DTU_LOGV("Setting charging power to %.02fW AC", _requestedPowerAc);

    uint16_t acPowerSetpoint = _requestedPowerAc * 10; // ac power in W*10

    TruckiUdp.beginPacket(config.GridCharger.Trucki.IpAddress, udpPort);
    TruckiUdp.print(String(acPowerSetpoint));
    TruckiUdp.endPacket();

    _lastControlCommandRequestMillis = millis();
}

void Provider::parseControlCommandResponse()
{
    int packetSize = TruckiUdp.parsePacket();
    if (0 == packetSize) { return; }

    auto const& truckiIp = IPAddress(Configuration.get().GridCharger.Trucki.IpAddress);
    if (TruckiUdp.remoteIP() != truckiIp) {
        DTU_LOGD("ignoring %d bytes from %s", packetSize, TruckiUdp.remoteIP().toString().c_str());
        TruckiUdp.flush(); // parsePacket() returns 0 while an unread packet is buffered
        return;
    }

    std::vector<char> buffer(packetSize + 1, '\0');
    int readBytes = TruckiUdp.read(buffer.data(), packetSize);
    if (readBytes <= 0) { return; }
    buffer[readBytes] = '\0'; // ensure null-terminated string

    DTU_LOGD("received %d bytes - %s", packetSize, buffer.data());

    // Parse packet format: "current_power;max_power;battery_state", e.g. "1000;1000;1"
    // - first number is the current AC power in W*10
    // - second number is the max AC power in W*10
    // - third number is the battery state and optional, not available in older versions
    float acPowerCurrent;
    float acPowerMax;
    int batteryState = -1;
    int parsedFields = sscanf(buffer.data(), "%f;%f;%d", &acPowerCurrent, &acPowerMax, &batteryState);
    if (parsedFields >= 2) {
        acPowerCurrent /= 10.0f; // Convert from W*10 to W
        acPowerMax /= 10.0f; // Convert from W*10 to W
    } else {
        DTU_LOGW("Invalid packet format: %s", buffer.data());
        return;
    }

    DTU_LOGV("acPowerCurrent: %f, acPowerMax: %f, batteryState: %d", acPowerCurrent, acPowerMax, batteryState);

    // Update data points
    {
        auto scopedLock = _dataCurrent.lock();
        _dataCurrent.add<DataPointLabel::AcPower>(acPowerCurrent);
        _dataCurrent.add<DataPointLabel::MaxAcPower>(acPowerMax);

        // only use batteryState when it could be parsed from the packet
        if (parsedFields == 3) {
            _batteryGridState = batteryState;
            _lastBatteryGridStateMillis = millis();

            switch (batteryState) {
                case 5:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VGRID_LOW"));
                    break;

                case 4:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VGRID_LOW_DELAYED"));
                    break;

                case 3:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VBAT_FULL_DELAYED"));
                    break;

                case 2:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VBAT_FULL"));
                    break;

                case 1:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VBAT_NORMAL"));
                    break;

                case 0:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.VBAT_LOW"));
                    break;

                default:
                    _dataCurrent.add<DataPointLabel::BatteryGridState>(std::string("trucki.UNKNOWN"));
                    break;
            }
        }
    }

    _stats->updateFrom(_dataCurrent);
}

void Provider::dataPollingLoopHelper(void* context)
{
    auto pInstance = static_cast<Provider*>(context);
    pInstance->dataPollingLoop();
    pInstance->_dataPollingTaskDone = true;
    vTaskDelete(nullptr);
}

void Provider::dataPollingLoop()
{
    std::unique_lock lock(_dataPollingMutex);

    while (!_stopPollingData) {
        auto elapsedMillis = millis() - _lastDataPoll;

        if (_lastDataPoll > 0 && elapsedMillis < DATA_POLLING_INTERVAL_MS) {
            auto sleepMs = DATA_POLLING_INTERVAL_MS - elapsedMillis;
            _dataPollingCv.wait_for(lock, std::chrono::milliseconds(sleepMs),
                    [this] { return _stopPollingData; }); // releases the mutex
            continue;
        }

        _lastDataPoll = millis();

        lock.unlock(); // polling can take quite some time
        pollData();
        lock.lock();
    }
}

void Provider::pollData()
{
    if (!_httpGetter) {
        DTU_LOGE("HTTP getter not initialized");
        return;
    }

    auto result = _httpGetter->performGetRequest();

    if (!result) {
        DTU_LOGE("Failed to get data from Trucki: %s", _httpGetter->getErrorText());
        return;
    }

    auto pStream = result.getStream();
    if (!pStream) {
        DTU_LOGE("Programmer error: HTTP request yields no stream");
        return;
    }

    JsonDocument data;
    const DeserializationError error = deserializeJson(data, *pStream);
    if (error) {
        DTU_LOGE("Unable to parse server response as JSON: %s", error.c_str());
        return;
    }

    {
        auto scopedLock = _dataCurrent.lock();

        addStringToDataPoints<DataPointLabel::ZEPC>(data, "ZEPCPOWER");
        addStringToDataPoints<DataPointLabel::State>(data, "MWPCSTATE");
        addFloatToDataPoints<DataPointLabel::Temperature>(data, "TEMP");
        addFloatToDataPoints<DataPointLabel::Efficiency>(data, "MWEFFICIENCY");
        addFloatToDataPoints<DataPointLabel::DayEnergy>(data, "DAYENERGY");
        addFloatToDataPoints<DataPointLabel::TotalEnergy>(data, "TOTALENERGY");

        addFloatToDataPoints<DataPointLabel::AcVoltage>(data, "VGRID");
        addFloatToDataPoints<DataPointLabel::AcPowerSetpoint>(data, "SETACPOWER");
        addFloatToDataPoints<DataPointLabel::AcPower>(data, "MQTT_ACDISPLAY_VALUE");

        addFloatToDataPoints<DataPointLabel::DcVoltage>(data, "VBAT");
        addFloatToDataPoints<DataPointLabel::DcVoltageSetpoint>(data, "VOUTSET");
        addFloatToDataPoints<DataPointLabel::DcPower>(data, "DCPOWER");
        addFloatToDataPoints<DataPointLabel::DcCurrent>(data, "IOUT");

        addFloatToDataPoints<DataPointLabel::DcVoltageOffline>(data, "VOUTOFFLINE");
        addFloatToDataPoints<DataPointLabel::DcCurrentOffline>(data, "IOUTOFFLINE");
        addFloatToDataPoints<DataPointLabel::MinAcPower>(data, "MQTT_MINPOWER_VALUE");
        addFloatToDataPoints<DataPointLabel::MaxAcPower>(data, "POWERLIMIT");
    }

    _stats->updateFrom(_dataCurrent);
}
} // namespace GridChargers::Trucki
