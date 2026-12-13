#pragma once
#include <cstdint>

// ucode_hash: the ucode's fingerprint (dsp_hle.cpp's ucode_hash, the same function as Dolphin's
// HashEctor, so values compare with Dolphin's "CurrentUCode CRC"). It picks the AX version's
// parameter-block layout and mixer-control encoding; see ax.cpp.
void ax_init(uint32_t ucode_hash);
void ax_process_cmdlist(uint32_t addr, uint16_t size);
