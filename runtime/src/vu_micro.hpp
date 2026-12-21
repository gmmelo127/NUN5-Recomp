#pragma once

#include "ps2/cpu.hpp"

#include <cstdint>
#include <vector>

namespace ps2::state {
class Stream;
}

namespace ps2::vu {

void state(ps2::state::Stream &s);
// In-memory snapshot for the frame-replay experiment.
void snapshot(std::vector<std::uint8_t> &out);
bool restore(const std::vector<std::uint8_t> &in);

void reset();
void run(int unit, std::uint32_t address);
// VU1 entry address of the program currently executing (diagnostic).
std::uint32_t current_entry();
void *current_fn();
// Register one precompiled native VU1 entry key (on-device AOT cache).
void register_aot_key(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *));
void register_aot_vu0_key(std::uint64_t key, void (*fn)(Vu0Regs &, std::uint8_t *));
void set_current_entry0(std::uint32_t pc);
std::uint32_t current_entry0();
// PS2_VU_BATCH_LOG diagnostic: vertices uploaded by VIF1 since the last entry.
void note_vif_words(std::uint32_t words, std::uint32_t cmd);
// PS2_VU_BATCH_LOG/TRI_SEQ diagnostic: bit 15 of the w of a V4 element sent by
// the VIF1 (the ADC bit as it arrives from the EE/model data).
void note_vif_w(std::uint32_t addr, bool bit);
void print_batch_w();
std::uint64_t current_key();
std::uint32_t last_kick();
void dump_vu1_regs(const char *path);
std::uint32_t vu1_top();
std::uint32_t note_kick_snapshot(const std::uint8_t *mem, std::uint32_t tops,
                        std::uint32_t addr, std::uint32_t entry);
std::uint32_t begin_packet();
std::uint32_t packet_seq();
bool kick_meta(std::uint32_t seq, std::uint32_t &tops, std::uint32_t &addr, std::uint32_t &entry);
bool kick_snapshot(std::uint32_t seq, std::uint8_t *out, std::uint32_t &tops,
                   std::uint32_t &addr, std::uint32_t &entry);
std::uint64_t last_kick_key();
std::uint32_t last_kick_entry();
std::uint32_t tpc(int unit);
void set_tops(std::uint32_t top, std::uint32_t itop);
void code_changed(int unit);
Vu0Regs &regs(int unit);
std::uint64_t interpreted_calls();
std::uint64_t aot_hits();
std::uint64_t aot_misses();

}
