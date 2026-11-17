#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace tomo {
// Redis-style binary units, evaluated only while rendering INFO.
inline std::string info_memory_human(uint64_t bytes) {
    const char* units[] = {"B", "K", "M", "G", "T", "P", "E"};
    unsigned unit = 0;
    double value = static_cast<double>(bytes);
    while (value >= 1024 && unit < 6) { value /= 1024; ++unit; }
    char text[48];
    if (!unit) std::snprintf(text, sizeof(text), "%lluB", static_cast<unsigned long long>(bytes));
    else std::snprintf(text, sizeof(text), "%.2f%s", value, units[unit]);
    return text;
}
}
