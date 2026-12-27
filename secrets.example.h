#pragma once

// Copy this file to secrets.h, then replace the API-key placeholder.
// Do not publish or commit secrets.h with a real key.

// Wi-Fi credentials, city and country are configured in the captive portal and
// stored in /weather-config.json on LittleFS, not in this header.
const char OWM_API_KEY[] = "YOUR_NEW_OPENWEATHERMAP_API_KEY";

// OpenWeatherMap description language. English works with the built-in fonts.
const char OWM_LANGUAGE[] = "en";

// Full E-Ink/weather refresh interval.
constexpr uint16_t UPDATE_INTERVAL_MINUTES = 60;
