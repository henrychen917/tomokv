#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace tomo {

class Server;

// Only boot, the main monitor thread and cold INFO/RESETSTAT paths use this state.
// The three rates are commands/s, input bytes/s and output bytes/s.
void info_stats_init(Server* server);
// True: nothing was counted, stored or freed since the tick before, and all three rates are zero.
bool info_stats_tick(Server& server);
// Is that still so? And the clock of the next sample begins now, not when the ticks stopped.
bool info_stats_quiet(Server& server);
void info_stats_resume();
std::array<uint64_t, 3> info_stats_rates();
uint64_t info_stats_observe_memory(uint64_t used_memory);
void info_stats_reset(uint64_t operations, uint64_t used_memory, uint64_t input_bytes = 0,
                      uint64_t output_bytes = 0);
void info_stats_script_memory(std::string& body);
void info_stats_memory_fields(std::string& body, uint64_t allocated, uint64_t resident,
                              uint64_t physical_memory);
// The server's one memory budget and its leases (docs/design/memory-and-eviction.md).
void info_stats_budget_fields(std::string& body, const Server& server);
void info_stats_cpu_fields(std::string& body);
void info_stats_build_fields(std::string& body);
const char* info_run_id();
const char* info_executable();
const char* info_config_file();

}  // namespace tomo
