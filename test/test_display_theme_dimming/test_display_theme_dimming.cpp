#include <unity.h>
#include "../../src/DisplayThemeDimming.h"

void setUp(void) {}
void tearDown(void) {}

void test_starts_with_day_theme(void) {
    DisplayThemeDimming dimming;
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 100.0f,
                             dimming.dutyCyclePercent(100.0f, 30.0f, 10.0f, 100.0f));
}

void test_uses_configured_duty_for_each_concrete_theme(void) {
    DisplayThemeDimming dimming;

    TEST_ASSERT_TRUE(dimming.setTheme("dark") == DisplayThemeUpdate::kApplied);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 30.0f,
                             dimming.dutyCyclePercent(100.0f, 30.0f, 10.0f, 100.0f));

    TEST_ASSERT_TRUE(dimming.setTheme("red-night") == DisplayThemeUpdate::kApplied);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 10.0f,
                             dimming.dutyCyclePercent(100.0f, 30.0f, 10.0f, 100.0f));
}

void test_auto_uses_its_own_duty_cycle(void) {
    DisplayThemeDimming dimming;

    TEST_ASSERT_TRUE(dimming.setTheme("auto") == DisplayThemeUpdate::kApplied);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 45.0f,
                             dimming.dutyCyclePercent(100.0f, 30.0f, 10.0f, 45.0f));

    TEST_ASSERT_TRUE(dimming.setTheme("night") == DisplayThemeUpdate::kUnknown);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 45.0f,
                             dimming.dutyCyclePercent(100.0f, 30.0f, 10.0f, 45.0f));
}

void test_duty_cycle_is_bounded_and_converted_to_8_bit_pwm(void) {
    TEST_ASSERT_EQUAL_UINT32(0, DisplayThemeDimming::pwmDuty(0.0f));
    TEST_ASSERT_EQUAL_UINT32(128, DisplayThemeDimming::pwmDuty(50.0f));
    TEST_ASSERT_EQUAL_UINT32(255, DisplayThemeDimming::pwmDuty(100.0f));
    TEST_ASSERT_EQUAL_UINT32(0, DisplayThemeDimming::pwmDuty(-5.0f));
    TEST_ASSERT_EQUAL_UINT32(255, DisplayThemeDimming::pwmDuty(120.0f));
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_starts_with_day_theme);
    RUN_TEST(test_uses_configured_duty_for_each_concrete_theme);
    RUN_TEST(test_auto_uses_its_own_duty_cycle);
    RUN_TEST(test_duty_cycle_is_bounded_and_converted_to_8_bit_pwm);
    return UNITY_END();
}
