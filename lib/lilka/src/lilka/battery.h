#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdint.h>

namespace lilka {

/// Номінальне значення напруги LiPo акумулятора, при якій вважається, що він порожній.
#define LILKA_DEFAULT_EMPTY_VOLTAGE 3.2
/// Номінальне значення напруги LiPo акумулятора, при якій вважається, що він повністю заряджений.
#define LILKA_DEFAULT_FULL_VOLTAGE 4.2

/// Номінальне значення верхнього резистора дільника напруги батареї в кОм (R4 = 33 кОм).
#define LILKA_DEFAULT_BATTERY_R_TOP 33
/// Номінальне значення нижнього резистора дільника напруги батареї в кОм (R2 = 100 кОм).
#define LILKA_DEFAULT_BATTERY_R_BOTTOM 100

#define LILKA_BATTERY_NVS_NAMESPACE    "battery"
#define LILKA_BATTERY_NVS_R_TOP_KEY    "r_top"
#define LILKA_BATTERY_NVS_R_BOTTOM_KEY "r_bottom"
#define LILKA_BATTERY_NVS_V_EMPTY_KEY  "v_empty"
#define LILKA_BATTERY_NVS_V_FULL_KEY   "v_full"

/// Кількість вибірок АЦП для медіанного фільтра сирого значення.
#define LILKA_BATTERY_RAW_SAMPLE_COUNT 32

/// \deprecated Залишено для зворотної сумісності; використовуйте `setTopResistor()` / `setBottomResistor()`.
#define LILKA_BATTERY_VOLTAGE_DIVIDER (100.0 / (33.0 + 100.0))

/// \deprecated Залишено для зворотної сумісності; використовуйте `readVoltage()`.
#define LILKA_BATTERY_MAX_MEASURABLE_VOLTAGE 3.1 / LILKA_BATTERY_VOLTAGE_DIVIDER // 4.123 V

/// Стан акумулятора.
enum BatteryStatus {
    BATTERY_STATUS_NOT_PRESENT = 0,
    BATTERY_STATUS_DISCHARGING,
    BATTERY_STATUS_CHARGING,
    BATTERY_STATUS_FULL,
};

/// Клас для вимірювання рівня заряду акумулятора.
/// Використовується для вимірювання напруги на акумуляторі через дільник напруги.
/// Вимірювання проводиться через ADC.
///
/// \note Цей клас не потрібно створювати вручну, оскільки він вже створений за замовчуванням і доступний як `lilka::battery`.
///
/// Приклад використання:
/// @code
/// #include <lilka.h>
///
/// void setup() {
///     lilka::begin();
/// }
///
/// void loop() {
///     int batteryLevel = lilka::battery.readLevel();
///     Serial.println("Заряд батареї: " + String(batteryLevel) + "%");
///     delay(1000);
/// }
/// @endcode
class Battery {
public:
    Battery();
    /// Почати вимірювання рівня заряду акумулятора.
    /// \warning Цей метод викликається автоматично при виклику `lilka::begin()`.
    void begin();
    /// Прочитати рівень заряду акумулятора.
    /// \return Рівень заряду акумулятора від 0 до 100. Якщо акумулятор відсутній, повертається -1.
    int readLevel();
    /// Прочитати напругу акумулятора в мілівольтах.
    /// \return Напруга акумулятора в мВ, або 0 якщо акумулятор відсутній.
    uint32_t readVoltage();
    /// Отримати поточний стан акумулятора.
    BatteryStatus getStatus();
    /// Прочитати сире значення АЦП напруги акумулятора.
    /// \return Значення АЦП напруги акумулятора від 0 до 4095.
    /// \see readLevel
    uint16_t readRawValue();

    /// Встановити напругу акумулятора, при якій він вважається порожнім, та зберегти її в NVS.
    /// За замовчуванням використовується значення `LILKA_DEFAULT_EMPTY_VOLTAGE`.
    void setEmptyVoltage(float voltage);
    /// Встановити напругу акумулятора, при якій він вважається повним, та зберегти її в NVS.
    /// За замовчуванням використовується значення `LILKA_DEFAULT_FULL_VOLTAGE`.
    void setFullVoltage(float voltage);
    /// Отримати напругу акумулятора, при якій він вважається порожнім.
    float getEmptyVoltage();
    /// Отримати напругу акумулятора, при якій він вважається повним.
    float getFullVoltage();

    /// Встановити номінал верхнього резистора дільника напруги та зберегти його в NVS.
    /// Номінали верхнього і нижнього резисторів мають бути в однакових одиницях (наприклад, у кОм або Ом).
    /// \param value Номінал верхнього резистора (має бути > 0).
    void setTopResistor(uint32_t value);
    /// Встановити номінал нижнього резистора дільника напруги та зберегти його в NVS.
    /// Номінали верхнього і нижнього резисторів мають бути в однакових одиницях (наприклад, у кОм або Ом).
    /// \param value Номінал нижнього резистора (має бути > 0).
    void setBottomResistor(uint32_t value);
    /// Отримати номінал верхнього резистора дільника напруги.
    uint32_t getTopResistor();
    /// Отримати номінал нижнього резистора дільника напруги.
    uint32_t getBottomResistor();

private:
    struct CurvePoint {
        uint16_t mv;
        uint8_t soc;
    };

    static constexpr size_t kCurvePoints = 12;

    void update();
    void resetState();
    void rebuildCurve();
    // cppcheck-suppress unusedPrivateFunction
    int32_t calculateSoC(uint32_t vCellMv) const;
    void setDividerResistor(const char* nvsKey, uint32_t& target, uint32_t value);
    void setVoltageThreshold(const char* nvsKey, float& target, float value);

    float emptyVoltage;
    float fullVoltage;
    uint32_t rTop;
    uint32_t rBottom;
    CurvePoint curve[kCurvePoints];
    uint32_t smoothedMv;
    int32_t prevTrendMv;
    int32_t lastSoc;
    BatteryStatus lastStatus;
    uint32_t lastUpdateMs;
    bool hasSample;
    StaticSemaphore_t stateMutexBuffer;
    SemaphoreHandle_t stateMutex;
};

/// Екземпляр класу `Battery`, який можна використовувати для вимірювання рівня заряду акумулятора.
/// Вам не потрібно інстанціювати `Battery` вручну.
extern Battery battery;

} // namespace lilka
