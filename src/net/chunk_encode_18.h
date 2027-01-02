#ifndef OCH_EX_NET_CHUNK_ENCODE_18_H
#define OCH_EX_NET_CHUNK_ENCODE_18_H

// Server-side 1.8 (Protocol 47) chunk encoder: the inverse of
// decode_map_chunk() in chunk_data.cpp.
//
// It reads the SAME engine-native column layout ChunkData decodes into:
//   blocks[(lx*16 + lz)*128 + y]
//   data  [(lx*16 + lz)*64  + (y>>1)]  (low nibble = even y, high = odd y)
// and emits a complete framed S21 Map Chunk packet (id 0x21). The host's
// Level adapter (H2 streaming) only has to fill those arrays per chunk; the
// wire section ordering, LE u16 states, remap and light/biome regions live
// here and are locked by a round-trip unit test.

#include <cstdint>
#include <vector>

#include "net/chunk_data.h"

namespace och::net {

struct ChunkEncodeOptions {
    // Overworld sends sky-light region; nether/end do not.
    bool sky_light = true;
    // The engine recomputes lighting on chunk insert; emit uniform valid
    // nibbles so the 1.8 client accepts the packet. 0xF = full-bright sky.
    std::uint8_t sky_nibble = 0x0F;
    std::uint8_t block_nibble = 0x00;
    // 1.8 biome id for the whole column (1 = Plains).
    std::uint8_t biome = 1;
};

// Scans engine block ids and returns the bitmask of 16^3 sections (0..7,
// engine height 128) that contain at least one non-air block.
std::uint16_t compute_present_sections_128(const std::uint8_t* blocks);

// Builds the S21 packet from a filled ChunkData. `section_mask` selects the
// wire sections (use compute_present_sections_128 or a host terrain mask);
// only bits 0..7 are emitted. Returns an empty vector on invalid input.
std::vector<std::uint8_t> encode_map_chunk_packet(
    const ChunkData& chunk, std::uint16_t section_mask,
    const ChunkEncodeOptions& options = {});

}  // namespace och::net

#endif
