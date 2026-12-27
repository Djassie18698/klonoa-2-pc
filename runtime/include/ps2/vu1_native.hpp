#pragma once

// Native code in place of a game's VU1 microprograms (the "VIF level" of a port): when VIF1 starts or resumes a program (MSCAL, MSCNT)
// and the code that lies at a module's address is that module (by its hash), the module's handler runs instead of the recompiled or
// interpreted program. It reads what the program would read (the registers the game set up, VU1's data memory, TOP) and does what the
// program would do: build the GIF packet and kick it, or hand the draw to the renderer in a shorter form.
//
// A handler must leave behind everything a later program can see: the place the program would resume at (`tpc`), the registers that
// live across a resume, and (unless it draws without a packet) the packet in data memory. Anything it cannot do it refuses by
// returning false, and the program itself runs: the two can be mixed call by call.
//
// The switch: PS2_VU1_NATIVE, a comma list read left to right, starting from each module's default.
//   0 | off | none     every module off            1 | on | all      every module on
//   <name>             that module on              -<name> | <name>=0  that module off
//   <name>=verify      the handler runs on a copy, then the program itself runs, and data memory, `tpc`, the packets sent and the registers
//                      the module names are compared (differences are counted and the first ones logged)
//   <name>=strict      the same, and before each of the two runs every register the module does not name is overwritten: what the module
//                      says lives across a resume is then all there is
//   <name>=shadow      as verify, but the handler's packets are the ones that go out and the program's are dropped: the picture is
//                      the handler's while the timing of the run stays the program's (to compare pictures with the module off)
//   all=<mode>         the same for every module
//   <name>=<mode>      any other word is the module's own (see the module), e.g. `=shader`
// PS2_VU1_NATIVE_STATS=1 lists calls and handled calls per module at exit.
// Game-specific handlers live in port/<game>/ and register themselves with a static `Register` object.

#include "ps2/cpu.hpp"

#include <cstdint>
#include <string>

namespace ps2::vu1native {

struct Call {
    Vu0Regs &r;
    std::uint8_t *mem;  // VU1's data memory, 1024 quadwords
    std::uint32_t pc;   // where the program is started or resumed
    std::uint32_t top, itop;
    const std::string &mode;  // "" or the module's own word from the switch
};

struct Module {
    const char *name;
    const char *game;
    std::uint32_t address, size;  // the module's code: bytes of micro memory
    std::uint64_t hash;           // FNV-1a 64 of those bytes
    bool (*run)(Call &);
    bool on_by_default;
    std::uint32_t vf_checked;  // verify: the VF registers that must come out equal (bit n = vf n); data memory and tpc always are
    const char *live = nullptr;  // verify: single lanes and integer registers that must come out equal too, as "vf2.xyz vf6.z vi3";
                                // after "@2BF8" only where the program stops there; "clip" is the clip flag
    std::uint32_t entry = 0;    // one more place the module is started at, outside its own code (a stub that jumps to it); 0: none
    bool inner = false;         // a subroutine of other programs (JALR to `address`), which goes back through a register: the handler takes
                                // its place in the middle of a program, and sets `tpc` to where that goes on
    std::uint32_t scratch = 0, scratch_end = 0;  // quadwords of data memory in which the program only keeps something for itself while it
                                                 // runs: not compared, and in strict mode overwritten before each run like the registers
};

struct Register {
    explicit Register(const Module &module);
};

constexpr std::uint32_t kQwords = 1024;
inline std::uint8_t *qword(Call &c, std::uint32_t index) { return c.mem + (index & (kQwords - 1)) * 16; }

// XGKICK: the GIF packet at quadword `address` of data memory goes to PATH1, read as the vector unit reads it (not in verify mode).
void kick(Call &c, std::uint32_t address);
// The same for a packet that lies somewhere else (a draw in the renderer's own form).
void send(Call &c, const void *packet, std::uint32_t count);
// True while a handler runs only to be compared with the program (verify, shadow): it must then send exactly what the program sends.
bool comparing();

// For the runtime (vu_micro.cpp). `generation` changes when micro memory is written.
bool any();
bool dispatch(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop);
bool verifying();    // this dispatch, or the last one, is compared with the program
bool program_dry();  // and the program's own packets must not go out (shadow)
void compare(Vu0Regs &r, std::uint8_t *mem);
void program_packet(const std::uint8_t *mem, std::uint32_t address, std::uint32_t start, std::uint32_t count, bool first);
std::uint32_t returns_to();
bool inner(std::uint32_t pc);  // a program that jumps to `pc` may be calling a module with `inner`: dispatch_inner knows
bool dispatch_inner(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop);

// How the interpreter (vu_micro.cpp) reaches the functions above: through this table, which vu1_native.cpp hands over when it
// is linked in. The tests that build vu_micro.cpp on its own have no table, and the interpreter then runs every program itself.
struct Hook {
    bool (*any)();
    bool (*dispatch)(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop);
    bool (*verifying)();
    bool (*program_dry)();
    void (*compare)(Vu0Regs &r, std::uint8_t *mem);
    // while `verifying`: the program sends `count` quadwords from `start` (its packet lies at `address`; `first`: they begin it)
    void (*program_packet)(const std::uint8_t *mem, std::uint32_t address, std::uint32_t start, std::uint32_t count, bool first);
    bool (*inner)(std::uint32_t pc);
    std::uint32_t (*returns_to)();  // where the module asked last goes back to, when it is compared
    bool (*dispatch_inner)(Vu0Regs &r, std::uint8_t *mem, const std::uint8_t *code, std::uint32_t generation, std::uint32_t pc, std::uint32_t top, std::uint32_t itop);
    void (*report)();  // the counts, at the end of a run (a run with threads ends without its exit handlers)
};
void set_hook(const Hook *hook);  // defined in vu_micro.cpp

}
