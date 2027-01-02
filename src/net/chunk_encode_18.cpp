#include "net/chunk_encode_18.h"

#include <array>
#include <cstddef>

#include "net/block_remap.h"
#include "net/wire_codec.h"

namespace och::net {

namespace {

// Engine column-major indexing shared with the decoder (chunk_data.cpp).
int engine_column(int lx, int lz) { return (lx << 4) | lz; }

std::uint8_t engine_metadata(const std::uint8_t* data, int col, int y) {
    const int di = col * k_cd_column_nibbles + (y >> 1);
    const std::uint8_t packed = data[di];
    return (y & 1) ? static_cast<std::uint8_t>((packed >> 4) & 0x0F)
                   : static_cast<std::uint8_t>(packed & 0x0F);
}

void append_u16_le(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
}

void append_fill(std::vector<std::uint8_t>& out, std::size_t bytes,
                 std::uint8_t nibble) {
    const std::uint8_t fill =
        static_cast<std::uint8_t>((nibble & 0x0F) | ((nibble & 0x0F) << 4));
    out.insert(out.end(), bytes, fill);
}

}  // namespace

std::uint16_t compute_present_sections_128(const std::uint8_t* blocks) {
    if (!blocks) return 0;
    std::uint16_t mask = 0;
    for (int s = 0; s < k_och_sections; ++s) {
        bool non_empty = false;
        for (int ly = 0; ly < k_section_edge && !non_empty; ++ly) {
            const int y = s * k_section_edge + ly;
            for (int lz = 0; lz < k_section_edge && !non_empty; ++lz) {
                for (int lx = 0; lx < k_section_edge; ++lx) {
                    const int col = engine_column(lx, lz);
                    if (blocks[col * k_cd_column_blocks + y] != 0) {
                        non_empty = true;
                        break;
                    }
                }
            }
        }
        if (non_empty) mask = static_cast<std::uint16_t>(mask | (1u << s));
    }
    return mask;
}

std::vector<std::uint8_t> encode_map_chunk_packet(const ChunkData& chunk,
                                                  std::uint16_t section_mask,
                                                  const ChunkEncodeOptions& opt) {
    if (chunk.blocks.size() < static_cast<std::size_t>(k_cd_blocks_size) ||
        chunk.data.size() < static_cast<std::size_t>(k_cd_nibbles_size))
        return {};

    section_mask = clamp_section_mask_128(section_mask);
    if (section_mask == 0) return {};  // empty mask + ground-up is the unload packet

    std::vector<std::uint8_t> blob;
    blob.reserve(static_cast<std::size_t>(k_och_sections) *
                 (k_java_state_bytes + 2 * k_java_nibble_bytes) +
                 k_cd_biomes_size);

    // ---- Region 1: LE-u16 block states, one 8192-byte array per section ----
    for (int s = 0; s < k_och_sections; ++s) {
        if (((section_mask >> s) & 1u) == 0) continue;

        std::array<std::uint8_t, k_java_state_bytes> states{};
        for (int ly = 0; ly < k_section_edge; ++ly) {
            const int y = s * k_section_edge + ly;
            for (int lz = 0; lz < k_section_edge; ++lz) {
                for (int lx = 0; lx < k_section_edge; ++lx) {
                    const int col = engine_column(lx, lz);
                    const std::uint8_t och_id =
                        chunk.blocks[col * k_cd_column_blocks + y];
                    const std::uint8_t och_meta =
                        engine_metadata(chunk.data.data(), col, y);
                    const std::uint8_t java_id = block_och_to_java18(och_id);
                    const std::uint16_t state = static_cast<std::uint16_t>(
                        (static_cast<std::uint16_t>(java_id) << 4) |
                        (och_meta & 0x0F));
                    const int bi = (ly << 8) | (lz << 4) | lx;
                    states[bi * 2] = static_cast<std::uint8_t>(state & 0xFF);
                    states[bi * 2 + 1] =
                        static_cast<std::uint8_t>((state >> 8) & 0xFF);
                }
            }
        }
        blob.insert(blob.end(), states.begin(), states.end());
    }

    // ---- Region 2: block light (uniform valid nibbles) ----
    for (int s = 0; s < k_och_sections; ++s) {
        if (((section_mask >> s) & 1u) == 0) continue;
        append_fill(blob, k_java_nibble_bytes, opt.block_nibble);
    }

    // ---- Region 3: sky light (overworld) ----
    if (opt.sky_light) {
        for (int s = 0; s < k_och_sections; ++s) {
            if (((section_mask >> s) & 1u) == 0) continue;
            append_fill(blob, k_java_nibble_bytes, opt.sky_nibble);
        }
    }

    // ---- Region 4: 256 biomes ----
    if (chunk.has_biomes) {
        blob.insert(blob.end(), chunk.biomes, chunk.biomes + k_cd_biomes_size);
    } else {
        blob.insert(blob.end(), k_cd_biomes_size, opt.biome);
    }

    ByteWriter payload;
    payload.write_i32(chunk.chunk_x);
    payload.write_i32(chunk.chunk_z);
    payload.write_bool(true);  // ground-up continuous
    payload.write_u16(section_mask);
    payload.write_varint(static_cast<std::int32_t>(blob.size()));
    payload.write_bytes(blob.data(), blob.size());

    return frame_packet(0x21, payload);  // S21 Map Chunk
}

}  // namespace och::net
