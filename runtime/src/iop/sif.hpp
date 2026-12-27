#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace ps2::state {
class Stream;
}

namespace ps2::sif {

void state(ps2::state::Stream &s);

using HleServer = std::function<bool(std::uint32_t method, std::uint32_t args, std::uint32_t args_size, std::uint32_t ret, std::uint32_t ret_size)>;

void reset();
std::uint32_t get_reg(std::uint32_t reg);
void set_reg(std::uint32_t reg, std::uint32_t value);
std::uint32_t set_dma(std::uint32_t transfers, std::uint32_t count);
int dma_stat(std::uint32_t id);
void packet_processed();
void pump();
void dump();
// For the F9 report's thread list, all read-only: the RPC call (to which server, which function) an EE semaphore waits
// for, empty when none; one line per call the EE has sent and the IOP has not answered; what an IOP thread in an RPC wait (queue 0: a bind or a
// call it made) is waiting for.
std::string rpc_call_of_ee_semaphore(int sema);
std::string open_calls_text();
std::string iop_thread_rpc_wait(int thread, int queue);
// How many SIF commands with this id came from the EE with no IOP handler for them this run (dropped, as the console does).
std::uint64_t unhandled_commands(std::uint32_t cid);

// `thread`: the IOP thread that serves the server on the console. Servers with the same value take their calls one after the other: a call
// that comes while the thread holds another (its function returned false and the answer waits for complete_call) waits its turn. 0 means
// a thread of its own. kHleNoQueue is for a server whose held calls are never answered (a call that waits for an event that does not
// come here): it never keeps a later call waiting.
constexpr std::uint32_t kHleNoQueue = 0xFFFFFFFFu;
// `in_states` false: a server of a game's port (port/<game>), which is not written into save states. A state then loads in a run without
// that server too, and whoever registered it registers it again after a load (ps2/native.hpp, StateHooks).
void register_hle_server(std::uint32_t id, HleServer server, std::uint32_t thread = 0, bool in_states = true);
// The server the EE reaches under this id: 0 none, 1 an HLE one, 2 an IOP module's.
int server_kind(std::uint32_t id);
// Called each time the IOP has started (power-on, and every reboot the game asks for), after the runtime's own servers are registered:
// the place for a port to register its servers again. Kept for the whole run.
void on_iop_start(std::function<void()> callback);
// Asked for every module the EE loads from a file (LOADFILE's sceSifLoadModule): true = do not load it; the EE is told it loaded and
// started fine. For a port that stands in for that module natively. An empty function asks nobody.
void set_module_filter(std::function<bool(const std::string &path)> filter);
// One more filter beside that one (several native parts of a port, each with its own modules): a module is not loaded when any says true.
// Kept for the whole run.
void add_module_filter(std::function<bool(const std::string &path)> filter);
// How many modules the EE asked LOADFILE for this run, and how many of them a filter kept from loading.
std::uint32_t modules_asked();
std::uint32_t modules_stood_in();
std::optional<std::uint32_t> held_method(std::uint32_t id);
void complete_call(std::uint32_t id);
// The same at a later time. It is a job of the scheduler, so a save state holds it.
void complete_call_at(std::uint64_t time, std::uint32_t id);

}
