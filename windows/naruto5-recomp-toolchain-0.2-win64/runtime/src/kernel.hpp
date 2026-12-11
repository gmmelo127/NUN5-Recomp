#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>
#include <functional>

namespace ps2::state {
class Stream;
}

namespace ps2::kernel {

void state(ps2::state::Stream &s);
std::function<void()> alarm_action(int id);

void reset();
void start_main_thread(std::uint32_t entry, std::uint32_t gp, std::uint32_t argc, std::uint32_t argv);
void handle_syscall(Cpu &c, std::uint32_t pc);
void service(Cpu &c);
bool must_unwind();
bool in_handler();
bool interruptible();
int current_thread();
void on_vblank_start();
void on_hblank();
void wake_idle();
void force_wake(int id);
// Guest frame of the last normal release of the logic dispatcher thread (7).
// The retime mode uses it to tell gameplay (beat every second vblank) from
// loads/transitions, where the thread is not woken by the vblank chain.
unsigned long long logic_beat_frame();
// Real logic/content updates (thread 7 releases) since boot.
unsigned long long logic_updates();
void dump();

}
