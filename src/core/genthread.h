// main.cc calls run_fused_server_selected; the
// selector in reorder.cc calls run_fused_server when reorder=0. Read-local diagnostics
// are called by cmd/t_server.cc. Boot functions borrow the initialized Server and recovery
// plans through the Loaded barrier; they transfer a bound Unix fd to its selected IO
// owner. Fused instantiations live outside main.cc to isolate compiler budgets.
#pragma once

#include <memory>
#include <string>

namespace tomo {

struct BootRecovery;
class LateUnixListener;
class Server;
class ShutdownReportFinalLine;
class TlsContext;

// Main-thread fused lifecycle in genthread.cc; reorder.cc supplies its generated
// counterpart. Recovery precedes listener activation and readiness publication.
int run_fused_server(Server& server, std::unique_ptr<BootRecovery>& recovery,
                     TlsContext* tls_context, LateUnixListener& unix_listener,
                     ShutdownReportFinalLine& final_report);

// Selects the fused boot in reorder.cc before workers start. Keeping this choice
// outside genthread.cc isolates the FIFO hot loops from priority instantiations.
int run_fused_server_selected(Server& server, std::unique_ptr<BootRecovery>& recovery,
                              TlsContext* tls_context, LateUnixListener& unix_listener,
                              ShutdownReportFinalLine& final_report);

// INFO-only diagnostics. The caller must test read_local_enabled() before this call.
void append_read_local_thread_info(std::string& body, const Server& server);

}  // namespace tomo
