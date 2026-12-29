#ifndef DISPLAY_THEME_DIMMING_H
#define DISPLAY_THEME_DIMMING_H

#include <cmath>
#include <cstring>
#include <stdint.h>

enum class DisplayThemeUpdate {
    kApplied,
    kUnknown
};

class DisplayThemeDimming {
public:
    DisplayThemeUpdate setTheme(const char* value) {
        if (value == nullptr) {
            return DisplayThemeUpdate::kUnknown;
        }
        if (strcmp(value, "auto") == 0) {
            theme_ = Theme::kAuto;
            return DisplayThemeUpdate::kApplied;
        }
        if (strcmp(value, "day") == 0) {
            theme_ = Theme::kDay;
            return DisplayThemeUpdate::kApplied;
        }
        if (strcmp(value, "dark") == 0) {
            theme_ = Theme::kDark;
            return DisplayThemeUpdate::kApplied;
        }
        if (strcmp(value, "red-night") == 0) {
            theme_ = Theme::kRedNight;
            return DisplayThemeUpdate::kApplied;
        }
        return DisplayThemeUpdate::kUnknown;
    }

    float dutyCyclePercent(float day, float dark, float red_night, float automatic) const {
        switch (theme_) {
            case Theme::kDark:
                return clampPercent(dark);
            case Theme::kRedNight:
                return clampPercent(red_night);
            case Theme::kAuto:
                return clampPercent(automatic);
            case Theme::kDay:
            default:
                return clampPercent(day);
        }
    }

    static uint32_t pwmDuty(float percent) {
        if (!std::isfinite(percent)) {
            return 0;
        }
        const float bounded = clampPercent(percent);
        return static_cast<uint32_t>(lroundf(bounded * 255.0f / 100.0f));
    }

private:
    enum class Theme {
        kDay,
        kDark,
        kRedNight,
        kAuto
    };

    static float clampPercent(float percent) {
        if (!std::isfinite(percent) || percent <= 0.0f) {
            return 0.0f;
        }
        return percent >= 100.0f ? 100.0f : percent;
    }

    Theme theme_ = Theme::kDay;
};

#endif
