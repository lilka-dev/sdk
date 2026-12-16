#include <Arduino.h>
#include <Preferences.h>
#include <algorithm>
#include <driver/adc.h>

#include "battery.h"
#include "config.h"
#include "serial.h"

namespace lilka {

namespace {

struct NominalCurvePoint {
    uint16_t mv;
    uint8_t soc;
};

// 12-point empirical 1S LiPo Open-Circuit Voltage (OCV) profile
constexpr NominalCurvePoint kNominalLipoCurve[] = {
    {4180, 100},
    {4100, 90},
    {4000, 80},
    {3900, 70},
    {3830, 60},
    {3780, 50},
    {3740, 40},
    {3700, 30},
    {3650, 20},
    {3580, 10},
    {3450, 5},
    {3200, 0},
};

constexpr size_t kNominalCurveCount = sizeof(kNominalLipoCurve) / sizeof(kNominalLipoCurve[0]);
constexpr size_t kVoltageSampleCount = 16;
constexpr uint32_t kBatteryPresentThresholdMv = 500;
constexpr int32_t kChargingDeltaThresholdMv = 30;
constexpr uint32_t kMinUpdateIntervalMs = 200;

#if LILKA_VERSION >= 2
bool sampleVoltageMv(uint32_t& outVbatMv, uint32_t rTop, uint32_t rBottom) {
    uint32_t pinSamples[kVoltageSampleCount];
    for (size_t i = 0; i < kVoltageSampleCount; i++) {
        pinSamples[i] = analogReadMilliVolts(LILKA_BATTERY_ADC);
    }

    std::sort(pinSamples, pinSamples + kVoltageSampleCount);
    uint32_t medianPinMv = pinSamples[kVoltageSampleCount / 2];

    // If pin voltage is < 500 mV, battery is not connected (pulled down by circuit)
    if (medianPinMv < kBatteryPresentThresholdMv) {
        outVbatMv = 0;
        return false;
    }

    uint64_t vbatCalc = (static_cast<uint64_t>(medianPinMv) * (rTop + rBottom)) / rBottom;
    outVbatMv = static_cast<uint32_t>(vbatCalc);
    return true;
}
#endif

} // namespace

Battery::Battery() :
    emptyVoltage(LILKA_DEFAULT_EMPTY_VOLTAGE),
    fullVoltage(LILKA_DEFAULT_FULL_VOLTAGE),
    rTop(LILKA_DEFAULT_BATTERY_R_TOP),
    rBottom(LILKA_DEFAULT_BATTERY_R_BOTTOM),
    curve{},
    smoothedMv(0),
    prevTrendMv(0),
    lastSoc(-1),
    lastStatus(BATTERY_STATUS_NOT_PRESENT),
    lastUpdateMs(0),
    hasSample(false),
    stateMutexBuffer{},
    stateMutex(xSemaphoreCreateMutexStatic(&stateMutexBuffer)) {
    rebuildCurve();
}

void Battery::resetState() {
    smoothedMv = 0;
    prevTrendMv = 0;
    lastSoc = -1;
    lastStatus = BATTERY_STATUS_NOT_PRESENT;
    lastUpdateMs = 0;
    hasSample = false;
}

void Battery::rebuildCurve() {
    static_assert(kNominalCurveCount == kCurvePoints, "Nominal curve size must match kCurvePoints");

    uint32_t vEmptyMv = emptyVoltage > 0.0f ? static_cast<uint32_t>(emptyVoltage * 1000.0f) : 0;
    uint32_t vFullMv = fullVoltage > 0.0f ? static_cast<uint32_t>(fullVoltage * 1000.0f) : 0;

    if (vFullMv <= vEmptyMv) {
        for (size_t i = 0; i < kCurvePoints; i++) {
            curve[i].mv = kNominalLipoCurve[i].mv;
            curve[i].soc = kNominalLipoCurve[i].soc;
        }
        return;
    }

    constexpr uint32_t nominalEmptyMv = kNominalLipoCurve[kNominalCurveCount - 1].mv;
    constexpr uint32_t nominalFullMv = kNominalLipoCurve[0].mv;
    constexpr uint32_t nominalSpanMv = nominalFullMv - nominalEmptyMv;
    uint32_t targetSpanMv = vFullMv - vEmptyMv;

    for (size_t i = 0; i < kCurvePoints; i++) {
        uint32_t offsetMv = kNominalLipoCurve[i].mv - nominalEmptyMv;
        uint32_t scaledMv = vEmptyMv + (offsetMv * targetSpanMv) / nominalSpanMv;
        curve[i].mv = static_cast<uint16_t>(scaledMv);
        curve[i].soc = kNominalLipoCurve[i].soc;
    }
}

// cppcheck-suppress unusedPrivateFunction
int32_t Battery::calculateSoC(uint32_t vCellMv) const {
    if (vCellMv >= curve[0].mv) {
        return 100;
    }
    if (vCellMv <= curve[kCurvePoints - 1].mv) {
        return 0;
    }

    // Piecewise linear interpolation between curve points
    for (size_t i = 0; i < kCurvePoints - 1; i++) {
        uint16_t vHigh = curve[i].mv;
        uint16_t vLow = curve[i + 1].mv;

        if (vCellMv <= vHigh && vCellMv >= vLow) {
            uint8_t socHigh = curve[i].soc;
            uint8_t socLow = curve[i + 1].soc;
            uint32_t spanV = vHigh - vLow;
            if (spanV == 0) {
                return socLow;
            }
            uint32_t deltaV = vCellMv - vLow;
            uint32_t spanSoc = socHigh - socLow;
            return static_cast<int32_t>(socLow + (deltaV * spanSoc) / spanV);
        }
    }

    return 0;
}

void Battery::begin() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);

    Preferences prefs;
    if (prefs.begin(LILKA_BATTERY_NVS_NAMESPACE, true)) {
        rTop = prefs.getUInt(LILKA_BATTERY_NVS_R_TOP_KEY, LILKA_DEFAULT_BATTERY_R_TOP);
        rBottom = prefs.getUInt(LILKA_BATTERY_NVS_R_BOTTOM_KEY, LILKA_DEFAULT_BATTERY_R_BOTTOM);
        emptyVoltage = prefs.getFloat(LILKA_BATTERY_NVS_V_EMPTY_KEY, LILKA_DEFAULT_EMPTY_VOLTAGE);
        fullVoltage = prefs.getFloat(LILKA_BATTERY_NVS_V_FULL_KEY, LILKA_DEFAULT_FULL_VOLTAGE);
        prefs.end();
    } else {
        rTop = LILKA_DEFAULT_BATTERY_R_TOP;
        rBottom = LILKA_DEFAULT_BATTERY_R_BOTTOM;
        emptyVoltage = LILKA_DEFAULT_EMPTY_VOLTAGE;
        fullVoltage = LILKA_DEFAULT_FULL_VOLTAGE;
    }

    if (rTop == 0) {
        rTop = LILKA_DEFAULT_BATTERY_R_TOP;
    }
    if (rBottom == 0) {
        rBottom = LILKA_DEFAULT_BATTERY_R_BOTTOM;
    }
    if (!(emptyVoltage >= 0.0f)) {
        emptyVoltage = LILKA_DEFAULT_EMPTY_VOLTAGE;
    }
    if (!(fullVoltage > 0.0f)) {
        fullVoltage = LILKA_DEFAULT_FULL_VOLTAGE;
    }

    rebuildCurve();
    resetState();

#if LILKA_VERSION < 2
    serial.err("Battery is not supported in this version of Lilka");
#else
    pinMode(LILKA_BATTERY_ADC, INPUT_PULLDOWN); // If battery is not connected, the reading will be 0
    // adcX_config_channel_atten(adc1_channel_t channel, adc_atten_t atten)
    LILKA_BATTERY_ADC_FUNC(config_channel_atten)(LILKA_BATTERY_ADC_CHANNEL, ADC_ATTEN_DB_12); // 0..3100mV
    // adcX_config_width(adc_width_t width)
    LILKA_BATTERY_ADC_FUNC(config_width)(ADC_WIDTH_BIT_12);
#endif

    xSemaphoreGive(stateMutex);
}

void Battery::update() {
#if LILKA_VERSION < 2
    resetState();
#else
    uint32_t nowMs = millis();
    if (hasSample && static_cast<uint32_t>(nowMs - lastUpdateMs) < kMinUpdateIntervalMs) {
        return;
    }

    uint32_t rawVbatMv = 0;

    if (!sampleVoltageMv(rawVbatMv, rTop, rBottom)) {
        resetState();
        lastUpdateMs = nowMs;
        hasSample = true;
        return;
    }

    // EMA smoothing: smoothed = (alpha * raw + (1 - alpha) * prev), alpha = 0.2
    if (smoothedMv == 0) {
        smoothedMv = rawVbatMv;
        prevTrendMv = static_cast<int32_t>(rawVbatMv);
    } else {
        smoothedMv = (rawVbatMv * 2 + smoothedMv * 8) / 10;
    }

    int32_t instantSoc = calculateSoC(smoothedMv);

    BatteryStatus status = BATTERY_STATUS_DISCHARGING;
    if (smoothedMv >= curve[0].mv) {
        status = BATTERY_STATUS_FULL;
    } else if (static_cast<int32_t>(smoothedMv) - prevTrendMv > kChargingDeltaThresholdMv) {
        // Voltage is climbing by >30 mV over measurement window -> Charging
        status = BATTERY_STATUS_CHARGING;
    }

    // Update trend tracking mark slowly
    prevTrendMv = (prevTrendMv * 9 + static_cast<int32_t>(smoothedMv)) / 10;

    // Anti-flicker monotonicity during discharge:
    // do not let SoC fluctuate upward by 1-2% due to momentary CPU idle
    int32_t finalSoc = instantSoc;
    if (status == BATTERY_STATUS_DISCHARGING && lastSoc >= 0) {
        if (instantSoc > lastSoc && (instantSoc - lastSoc) < 3) {
            finalSoc = lastSoc;
        }
    }

    lastSoc = finalSoc;
    lastStatus = status;
    lastUpdateMs = nowMs;
    hasSample = true;
#endif
}

int Battery::readLevel() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    update();
    int result = lastSoc;
    xSemaphoreGive(stateMutex);
    return result;
}

uint32_t Battery::readVoltage() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    update();
    uint32_t result = smoothedMv;
    xSemaphoreGive(stateMutex);
    return result;
}

BatteryStatus Battery::getStatus() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    update();
    BatteryStatus result = lastStatus;
    xSemaphoreGive(stateMutex);
    return result;
}

uint16_t Battery::readRawValue() {
#if LILKA_VERSION < 2
    return 0;
#else
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    // Sample ADC LILKA_BATTERY_RAW_SAMPLE_COUNT times and pick the median
    uint16_t values[LILKA_BATTERY_RAW_SAMPLE_COUNT];
    for (int i = 0; i < LILKA_BATTERY_RAW_SAMPLE_COUNT; i++) {
        values[i] = analogRead(LILKA_BATTERY_ADC);
    }
    xSemaphoreGive(stateMutex);
    std::sort(values, values + LILKA_BATTERY_RAW_SAMPLE_COUNT);
    return values[LILKA_BATTERY_RAW_SAMPLE_COUNT / 2];
#endif
}

void Battery::setVoltageThreshold(const char* nvsKey, float& target, float value) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    target = value;
    rebuildCurve();

    Preferences prefs;
    if (prefs.begin(LILKA_BATTERY_NVS_NAMESPACE, false)) {
        prefs.putFloat(nvsKey, value);
        prefs.end();
    }

    lastSoc = -1;
    lastStatus = BATTERY_STATUS_NOT_PRESENT;
    lastUpdateMs = 0;
    hasSample = false;
    xSemaphoreGive(stateMutex);
}

void Battery::setEmptyVoltage(float voltage) {
    if (!(voltage >= 0.0f)) {
        return;
    }
    setVoltageThreshold(LILKA_BATTERY_NVS_V_EMPTY_KEY, emptyVoltage, voltage);
}

void Battery::setFullVoltage(float voltage) {
    if (!(voltage > 0.0f)) {
        return;
    }
    setVoltageThreshold(LILKA_BATTERY_NVS_V_FULL_KEY, fullVoltage, voltage);
}

float Battery::getEmptyVoltage() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    float result = emptyVoltage;
    xSemaphoreGive(stateMutex);
    return result;
}

float Battery::getFullVoltage() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    float result = fullVoltage;
    xSemaphoreGive(stateMutex);
    return result;
}

void Battery::setDividerResistor(const char* nvsKey, uint32_t& target, uint32_t value) {
    if (value == 0) {
        return;
    }

    xSemaphoreTake(stateMutex, portMAX_DELAY);

    target = value;

    Preferences prefs;
    if (prefs.begin(LILKA_BATTERY_NVS_NAMESPACE, false)) {
        prefs.putUInt(nvsKey, value);
        prefs.end();
    }

    // Reset smoothing state so the new divider takes effect immediately
    resetState();
    xSemaphoreGive(stateMutex);
}

void Battery::setTopResistor(uint32_t value) {
    setDividerResistor(LILKA_BATTERY_NVS_R_TOP_KEY, rTop, value);
}

void Battery::setBottomResistor(uint32_t value) {
    setDividerResistor(LILKA_BATTERY_NVS_R_BOTTOM_KEY, rBottom, value);
}

uint32_t Battery::getTopResistor() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    uint32_t result = rTop;
    xSemaphoreGive(stateMutex);
    return result;
}

uint32_t Battery::getBottomResistor() {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    uint32_t result = rBottom;
    xSemaphoreGive(stateMutex);
    return result;
}

Battery battery;

} // namespace lilka
