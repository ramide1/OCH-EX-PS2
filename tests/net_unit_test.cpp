#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <zlib.h>

#include "net/block_interact.h"
#include "net/block_remap.h"
#include "net/chunk_data.h"
#include "net/chunk_encode_18.h"
#include "net/master_directory.h"
#include "net/master_relay_transport.h"
#include "net/master_room.h"
#include "net/movement_math.h"
#include "net/proto47.h"
#include "net/proto47_session.h"
#include "net/proto47_server.h"
#include "net/server_session.h"
#include "net/transport.h"
#include "net/wire_codec.h"
#include "platform/dialog.h"

namespace {

using namespace och::net;
using namespace och::net::proto47;

int g_failed = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::printf("FAIL: %s\n", msg);
        ++g_failed;
    }
}

void test_varint_and_varlong() {
    using namespace och::net;
    const std::int32_t samples[] = {
        0, 1, 2, 127, 128, 255, 25565, 2097151,
        std::numeric_limits<std::int32_t>::max(),
        -1, -2147483648,
    };

    for (std::int32_t v : samples) {
        ByteWriter w;
        w.write_varint(v);
        ByteReader r(w.data(), w.size());
        const auto res = r.read_varint();
        expect_true(res.ok() && res.value == v && r.at_end(), "varint round-trip");
    }

    const std::uint8_t too_long[] = {0x80, 0x80, 0x80, 0x80, 0x80, 0x01};
    ByteReader bad_r(too_long, sizeof(too_long));
    expect_true(bad_r.read_varint().error == WireError::varint_too_long, "varint too long");

    const std::int64_t lsamples[] = {0LL, 127LL, 128LL, -1LL, std::numeric_limits<std::int64_t>::max(), std::numeric_limits<std::int64_t>::min()};
    for (std::int64_t v : lsamples) {
        ByteWriter w;
        w.write_varlong(v);
        ByteReader r(w.data(), w.size());
        const auto res = r.read_varlong();
        expect_true(res.ok() && res.value == v && r.at_end(), "varlong round-trip");
    }
}

void test_primitives_and_pos() {
    using namespace och::net;
    ByteWriter w;
    w.write_bool(true);
    w.write_i8(-42);
    w.write_u16(0xBEEFU);
    w.write_i32(0x12345678);
    w.write_i64(0x0102030405060708LL);
    w.write_f32(3.5F);
    w.write_f64(-12.25);
    expect_true(w.write_string("OCH-EX") == WireError::ok, "write_string");
    w.write_block_pos(BlockPos{-123, 64, 456});

    ByteReader r(w.data(), w.size());
    expect_true(r.read_bool().value == true, "bool");
    expect_true(r.read_i8().value == -42, "i8");
    expect_true(r.read_u16().value == 0xBEEFU, "u16");
    expect_true(r.read_i32().value == 0x12345678, "i32");
    expect_true(r.read_i64().value == 0x0102030405060708LL, "i64");
    expect_true(std::fabs(r.read_f32().value - 3.5F) < 1e-6F, "f32");
    expect_true(std::fabs(r.read_f64().value - (-12.25)) < 1e-9, "f64");
    const auto s = r.read_string();
    expect_true(s.ok() && s.value == "OCH-EX", "string");
    const auto p = r.read_block_pos();
    expect_true(p.ok() && p.value == (BlockPos{-123, 64, 456}), "block_pos");
    expect_true(r.at_end(), "reader at end");
}

void test_block_remap() {
    using namespace och::net;
    expect_true(block_java18_to_och(1) == 1, "stone identity");
    expect_true(block_java18_to_och(125) == 157, "125 -> 157");
    expect_true(block_java18_to_och(126) == 158, "126 -> 158");
    expect_true(block_java18_to_och(157) == 125, "157 -> 125");
    expect_true(block_java18_to_och(158) == 126, "158 -> 126");
    expect_true(block_java18_to_och(166) == 0, "barrier -> air");
    expect_true(block_och_to_java18(244) == 59, "beetroot -> wheat");
    expect_true(clamp_section_mask_128(0xFFFFU) == 0x00FFU, "clamp mask 128");
    expect_true(y_in_och_bounds(0) && y_in_och_bounds(127) && !y_in_och_bounds(128) && !y_in_och_bounds(-1), "y bounds");

    const auto dp_lower = remap_java18_block_state(175, 2);   // double tallgrass lower
    const auto dp_fern = remap_java18_block_state(175, 3);    // large fern lower
    const auto dp_upper = remap_java18_block_state(175, 10);  // upper half (8|2)
    expect_true(dp_lower.id == 31 && dp_lower.metadata == 1, "double plant lower -> common tallgrass");
    expect_true(dp_fern.id == 31 && dp_fern.metadata == 2, "double plant fern -> fern");
    expect_true(dp_upper.id == 0 && dp_upper.metadata == 0, "double plant upper -> air");

    std::vector<std::uint8_t> sec(4096U, 1U);
    sec[10] = 125U;
    sec[20] = 158U;
    remap_chunk_section_java18_to_och(sec.data());
    expect_true(sec[10] == 157U && sec[20] == 126U && sec[0] == 1U, "section remap");
}

void test_proto47_and_transport() {
    using namespace och::net;
    using namespace och::net::proto47;

    const auto hs = encode_handshake({k_protocol_version, "127.0.0.1", 25565, ConnState::login});
    const auto peek = peek_packet_frame(hs.data(), hs.size());
    expect_true(peek.error == WireError::ok && peek.complete, "handshake frame peek");

    ByteReader r(hs.data() + peek.header_bytes, peek.body_bytes);
    expect_true(r.read_varint().value == 0x00, "handshake packet id");
    expect_true(r.read_varint().value == 47, "handshake protocol 47");
    expect_true(r.read_string().value == "127.0.0.1", "handshake host");
    expect_true(r.read_u16().value == 25565U, "handshake port");
    expect_true(r.read_varint().value == static_cast<std::int32_t>(ConnState::login), "handshake next_state");

    const auto ls = encode_login_start("PS2Player");
    const auto ls_peek = peek_packet_frame(ls.data(), ls.size());
    ByteReader lsr(ls.data() + ls_peek.header_bytes, ls_peek.body_bytes);
    expect_true(lsr.read_varint().value == 0x00, "login_start id");
    expect_true(lsr.read_string().value == "PS2Player", "login_start user");

    // Decode Block Change (id 125, meta 3 -> state_id (125<<4)|3)
    ByteWriter bcw;
    bcw.write_block_pos(BlockPos{10, 64, -20});
    bcw.write_varint((125 << 4) | 3);
    ByteReader bcr(bcw.data(), bcw.size());
    const auto bc = decode_block_change(bcr);
    expect_true(bc.ok() && bc.value.pos == (BlockPos{10, 64, -20}) && bc.value.block_id() == 125 && bc.value.metadata() == 3, "block_change decode");

    // Chat truncates to 100 characters (not bytes), on UTF-8 boundaries.
    const auto chat = encode_chat(std::string(150U, 'a'));
    const auto chat_peek = peek_packet_frame(chat.data(), chat.size());
    ByteReader chat_r(chat.data() + chat_peek.header_bytes, chat_peek.body_bytes);
    (void)chat_r.read_varint();
    const auto chat_msg = chat_r.read_string();
    expect_true(chat_msg.ok() && chat_msg.value == std::string(100U, 'a'), "chat truncated to 100 chars");

    std::string wide;
    for (int i = 0; i < 60; ++i) wide += "\xC3\xA9"; // 60x 'e-acute', 120 bytes
    const auto chat2 = encode_chat(wide);
    const auto chat2_peek = peek_packet_frame(chat2.data(), chat2.size());
    ByteReader chat2_r(chat2.data() + chat2_peek.header_bytes, chat2_peek.body_bytes);
    (void)chat2_r.read_varint();
    const auto chat2_msg = chat2_r.read_string();
    expect_true(chat2_msg.ok() && chat2_msg.value == wide, "chat multibyte under char cap kept");

    // 1.8 chat JSON -> plain text.
    expect_true(chat_json_to_plain("{\"text\":\"hola\"}") == "hola", "chat json text");
    expect_true(chat_json_to_plain(
                    "{\"translate\":\"chat.type.text\",\"with\":[{\"text\":\"Steve\"},{\"text\":\"hi\"}]}") ==
                    "<Steve> hi",
                "chat json translate chat.type.text");
    expect_true(chat_json_to_plain("{\"text\":\"\",\"extra\":[{\"text\":\"a\"},{\"text\":\"b\"}]}") == "ab",
                "chat json extra");

    // S06/S07/C16 codecs.
    ByteWriter uh;
    uh.write_f32(19.5F); uh.write_varint(18); uh.write_f32(4.0F);
    ByteReader uhr(uh.data(), uh.size());
    const auto uhv = decode_update_health(uhr);
    expect_true(uhv.ok() && std::fabs(uhv.value.health - 19.5F) < 0.01F &&
                uhv.value.food == 18 && std::fabs(uhv.value.saturation - 4.0F) < 0.01F,
                "update health decode");

    ByteWriter rs;
    rs.write_i32(-1); rs.write_u8(2); rs.write_u8(0); (void)rs.write_string("default", 32U);
    ByteReader rsr(rs.data(), rs.size());
    const auto rsv = decode_respawn(rsr);
    expect_true(rsv.ok() && rsv.value.dimension == -1 && rsv.value.gamemode == 0 &&
                rsv.value.level_type == "default", "respawn decode");

    const auto cs = encode_client_status({0});
    const auto cs_peek = peek_packet_frame(cs.data(), cs.size());
    ByteReader csr(cs.data() + cs_peek.header_bytes, cs_peek.body_bytes);
    expect_true(csr.read_varint().value == static_cast<std::int32_t>(ServerboundId::play_client_status),
                "client status id");
    expect_true(csr.read_varint().value == 0, "client status action");

    auto transport = create_default_transport();
    expect_true(transport != nullptr && !transport->is_connected(), "default transport");
}

// ---------------------------------------------------------------------------
// Proto47Session tests with an in-memory scripted transport (no sockets).
// ---------------------------------------------------------------------------

class ScriptedTransport : public och::net::ITransport {
public:
    NetStatus connect(std::string_view, std::uint16_t) override {
        connected = true;
        ++connects;
        return connect_result;
    }
    void disconnect() noexcept override {
        connected = false;
        ++disconnects;
    }
    bool is_connected() const noexcept override { return connected; }
    NetStatus send_all(const std::uint8_t* data, std::size_t size) override {
        if (send_result != NetStatus::ok) return send_result;
        sent.insert(sent.end(), data, data + size);
        ++sends;
        return NetStatus::ok;
    }
    RecvResult recv_some(std::uint8_t* dst, std::size_t max_bytes) override {
        if (!connected) return {0U, NetStatus::disconnected};
        if (in.empty()) return {0U, NetStatus::would_block};
        const std::size_t n = in.size() < max_bytes ? in.size() : max_bytes;
        std::memcpy(dst, in.data(), n);
        in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(n));
        return {n, NetStatus::ok};
    }

    bool connected = false;
    int connects = 0;
    int disconnects = 0;
    int sends = 0;
    NetStatus connect_result = NetStatus::ok;
    NetStatus send_result = NetStatus::ok;
    std::vector<std::uint8_t> in;
    std::vector<std::uint8_t> sent;
};

namespace {

using och::net::proto47::SessionConfig;
using och::net::proto47::SessionEvent;
using och::net::proto47::SessionEventKind;
using och::net::proto47::SessionStatus;
using och::net::proto47::Proto47Session;

std::vector<SessionEvent> drain_events(Proto47Session& session) {
    std::vector<SessionEvent> out;
    SessionEvent ev;
    while (session.pop_event(ev)) out.push_back(std::move(ev));
    return out;
}

// Builds a complete uncompressed frame from an already-built payload.
std::vector<std::uint8_t> make_frame(std::int32_t packet_id, const ByteWriter& payload) {
    return frame_packet(packet_id, payload);
}

// Builds a complete compressed frame (S03 threshold already active) from a
// raw packet body [VarInt id][payload].
std::vector<std::uint8_t> make_compressed_frame(const std::vector<std::uint8_t>& body) {
    uLong bound = ::compressBound(static_cast<uLong>(body.size()));
    std::vector<std::uint8_t> compressed(static_cast<std::size_t>(bound));
    uLongf dest_len = static_cast<uLongf>(bound);
    const int z = ::compress2(compressed.data(), &dest_len, body.data(),
                              static_cast<uLong>(body.size()), Z_DEFAULT_COMPRESSION);
    expect_true(z == Z_OK, "test helper compress2");
    compressed.resize(static_cast<std::size_t>(dest_len));

    ByteWriter inner;
    inner.write_varint(static_cast<std::int32_t>(body.size()));
    inner.write_bytes(compressed.data(), compressed.size());

    ByteWriter outer;
    outer.write_varint(static_cast<std::int32_t>(inner.size()));
    outer.write_bytes(inner.data(), inner.size());
    return outer.buffer();
}

std::vector<std::uint8_t> packet_body(std::int32_t packet_id, const ByteWriter& payload) {
    ByteWriter body(payload.size() + k_max_varint_bytes);
    body.write_varint(packet_id);
    body.write_bytes(payload.data(), payload.size());
    return body.buffer();
}

// Parses the single frame currently in `bytes` and returns its packet id,
// leaving a reader over the payload (after the id).
ByteReader payload_reader(const std::vector<std::uint8_t>& bytes, std::int32_t& id_out) {
    const FramePeekResult peek = peek_packet_frame(bytes.data(), bytes.size());
    expect_true(peek.complete && peek.error == WireError::ok, "outbound frame complete");
    ByteReader frame(bytes.data() + peek.header_bytes, peek.body_bytes);
    id_out = frame.read_varint().value;
    return ByteReader(bytes.data() + peek.header_bytes + frame.position(),
                      peek.body_bytes - frame.position());
}

void test_session_login_keepalive_and_play_packets() {
    auto* raw = new ScriptedTransport();
    std::unique_ptr<ITransport> transport(raw);
    Proto47Session session(std::move(transport));

    SessionConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.username = "Tester";
    expect_true(session.connect(cfg) == SessionStatus::ok, "session connect");
    expect_true(raw->connects == 1 && raw->sent.size() > 0, "handshake+login sent");
    expect_true(session.state() == ConnState::login, "state=login after connect");

    // Login Success -> play.
    ByteWriter login;
    login.write_string("00000000-0000-0000-0000-000000000001");
    login.write_string("Tester");
    raw->in = make_frame(0x02, login);
    expect_true(session.poll() == SessionStatus::ok, "poll login success");
    auto evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::login_success,
                "one login_success event");
    expect_true(session.state() == ConnState::play, "state=play after success");

    // Join Game.
    ByteWriter join;
    join.write_i32(77);
    join.write_u8(0);
    join.write_i8(0);
    join.write_u8(1);
    join.write_u8(20);
    join.write_string("default");
    join.write_bool(false);
    raw->in = make_frame(0x01, join);
    session.poll();
    evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::join_game
                && evs[0].join.entity_id == 77, "join_game decoded");
    expect_true(session.entity_id() == 77, "session entity id stored");

    // Keep Alive -> event + automatic C00 reply with the same id.
    raw->sent.clear();
    ByteWriter keep;
    keep.write_varint(123456);
    raw->in = make_frame(0x00, keep);
    expect_true(session.poll() == SessionStatus::ok, "poll keep alive");
    evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::keep_alive
                && evs[0].value == 123456, "keep_alive event id");
    expect_true(raw->sent.size() > 0, "keep alive reply written");
    std::int32_t reply_id = -1;
    ByteReader reply = payload_reader(raw->sent, reply_id);
    expect_true(reply_id == 0x00 && reply.read_varint().value == 123456,
                "C00 keep alive echoes id");

    // Chat + Spawn Position + Block Change coalesced in one poll.
    ByteWriter chat;
    chat.write_string("hola");
    ByteWriter spawn;
    spawn.write_block_pos(BlockPos{1, 64, -2});
    ByteWriter block;
    block.write_block_pos(BlockPos{10, 65, 11});
    block.write_varint((5 << 4) | 0);
    raw->in.clear();
    const auto f_chat = make_frame(0x02, chat);
    const auto f_spawn = make_frame(0x05, spawn);
    const auto f_block = make_frame(0x23, block);
    raw->in.insert(raw->in.end(), f_chat.begin(), f_chat.end());
    raw->in.insert(raw->in.end(), f_spawn.begin(), f_spawn.end());
    raw->in.insert(raw->in.end(), f_block.begin(), f_block.end());
    session.poll();
    evs = drain_events(session);
    expect_true(evs.size() == 3, "three coalesced play events");
    expect_true(evs[0].kind == SessionEventKind::chat && evs[0].text == "hola", "chat event");
    expect_true(evs[1].kind == SessionEventKind::spawn_position
                && evs[1].blockPos == (BlockPos{1, 64, -2}), "spawn pos event");
    expect_true(evs[2].kind == SessionEventKind::block_change
                && evs[2].block.block_id() == 5, "block change event");

    // Unknown play packet is ignored but counted.
    ByteWriter weird;
    weird.write_i32(0xDEAD);
    raw->in = make_frame(0x55, weird);
    session.poll();
    expect_true(session.unknown_packet_count() == 1, "unknown packet counted");
    expect_true(drain_events(session).empty(), "unknown packet yields no event");
}

void test_session_fragmentation() {
    auto* raw = new ScriptedTransport();
    Proto47Session session{std::unique_ptr<ITransport>(raw)};
    SessionConfig cfg;
    cfg.username = "Frag";
    session.connect(cfg);

    // A large chat frame (>127 bytes -> 2-byte length varint) in play.
    ByteWriter login;
    login.write_string("u");
    login.write_string("Frag");
    raw->in = make_frame(0x02, login);
    session.poll();
    drain_events(session);

    ByteWriter chat;
    chat.write_string(std::string(200, 'x'));
    const std::vector<std::uint8_t> frame = make_frame(0x02, chat);
    expect_true(frame.size() > 128, "fragment test frame uses 2-byte length");

    // First byte alone: truncated length varint, must wait without error.
    raw->in.assign(frame.begin(), frame.begin() + 1);
    expect_true(session.poll() == SessionStatus::ok, "truncated header waits");
    expect_true(drain_events(session).empty(), "no event for partial header");

    // A middle chunk: header complete but body incomplete.
    raw->in.assign(frame.begin() + 1, frame.begin() + 6);
    expect_true(session.poll() == SessionStatus::ok, "partial body waits");
    expect_true(drain_events(session).empty(), "no event for partial body");

    // Remainder completes the frame.
    raw->in.assign(frame.begin() + 6, frame.end());
    expect_true(session.poll() == SessionStatus::ok, "final fragment completes");
    auto evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::chat
                && evs[0].text == std::string(200, 'x'), "reassembled chat intact");
}

void test_session_compression() {
    auto* raw = new ScriptedTransport();
    Proto47Session session{std::unique_ptr<ITransport>(raw)};
    SessionConfig cfg;
    cfg.username = "Zlib";
    session.connect(cfg);

    // Protocol 47 order: S03 Set Compression comes BEFORE Login Success,
    // and the S03 frame itself is still uncompressed.
    ByteWriter comp;
    comp.write_varint(16);
    raw->in = make_frame(0x03, comp);
    session.poll();
    auto evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::set_compression
                && evs[0].value == 16, "set compression event");
    expect_true(session.compression_threshold() == 16, "threshold stored");

    // Every later frame uses compression framing. Login Success is small,
    // but the helper sends it as a real zlib frame, which must inflate.
    ByteWriter login;
    login.write_string("u2");
    login.write_string("Zlib");
    raw->in = make_compressed_frame(packet_body(0x02, login));
    expect_true(session.poll() == SessionStatus::ok, "poll compressed login success");
    evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::login_success,
                "compressed login success decoded");
    expect_true(session.state() == ConnState::play, "state=play after compressed login");

    // Compressed S02 Chat (body larger than 16).
    ByteWriter chat_payload;
    chat_payload.write_string("compressed hello!!");  // 18 chars
    const std::vector<std::uint8_t> body = packet_body(0x02, chat_payload);
    expect_true(body.size() >= 16, "chat body crosses threshold");
    raw->in = make_compressed_frame(body);
    expect_true(session.poll() == SessionStatus::ok, "poll compressed chat");
    evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::chat
                && evs[0].text == "compressed hello!!", "compressed chat decoded");

    // Outgoing small packet: compression framing with data length 0, then
    // the raw packet id + payload.
    raw->sent.clear();
    expect_true(session.send_chat("hi") == SessionStatus::ok, "send small chat");
    {
        const FramePeekResult sp = peek_packet_frame(raw->sent.data(), raw->sent.size());
        ByteReader small(raw->sent.data() + sp.header_bytes, sp.body_bytes);
        expect_true(small.read_varint().value == 0, "small frame data length 0");
        expect_true(small.read_varint().value == 0x01, "chat packet id");
        expect_true(small.read_string().value == "hi", "small chat payload");
        expect_true(small.at_end(), "small frame fully consumed");
    }

    // Outgoing large packet: real zlib stream that inflates back.
    raw->sent.clear();
    expect_true(session.send_chat(std::string(120, 'y')) == SessionStatus::ok,
                "send large chat");
    const FramePeekResult peek = peek_packet_frame(raw->sent.data(), raw->sent.size());
    ByteReader outer(raw->sent.data() + peek.header_bytes, peek.body_bytes);
    const std::int32_t out_data_len = outer.read_varint().value;
    expect_true(out_data_len > 0, "large outgoing frame is compressed");
    std::vector<std::uint8_t> inflated(static_cast<std::size_t>(out_data_len));
    uLongf dest = static_cast<uLongf>(out_data_len);
    const int z = ::uncompress(inflated.data(), &dest,
                               raw->sent.data() + peek.header_bytes + outer.position(),
                               static_cast<uLong>(peek.body_bytes - outer.position()));
    expect_true(z == Z_OK && dest == static_cast<uLongf>(out_data_len), "outgoing inflate");
    ByteReader back(inflated.data(), inflated.size());
    expect_true(back.read_varint().value == 0x01, "inflated chat id");
    // encode_chat truncates to the 100-character protocol cap.
    expect_true(back.read_string().value == std::string(100, 'y'), "inflated chat text");
}

void test_session_disconnect_and_oversized() {
    // Login Disconnect closes the session and reports the reason.
    {
        auto* raw = new ScriptedTransport();
        Proto47Session session{std::unique_ptr<ITransport>(raw)};
        SessionConfig cfg;
        session.connect(cfg);

        ByteWriter reason;
        reason.write_string("{\"text\":\"nope\"}");
        raw->in = make_frame(0x00, reason);
        const SessionStatus st = session.poll();
        expect_true(st == SessionStatus::closed, "login disconnect returns closed");
        auto evs = drain_events(session);
        expect_true(evs.size() == 1 && evs[0].kind == SessionEventKind::disconnected
                    && evs[0].text.find("nope") != std::string::npos, "disconnect reason");
        expect_true(session.state() == ConnState::closed && !raw->connected,
                    "transport closed after disconnect");
    }

    // A declared frame larger than the cap is a protocol error, not a crash.
    {
        auto* raw = new ScriptedTransport();
        Proto47Session session{std::unique_ptr<ITransport>(raw)};
        SessionConfig cfg;
        session.connect(cfg);

        ByteWriter huge_len;
        huge_len.write_varint(k_max_packet_bytes + 1U);
        raw->in = huge_len.buffer();
        const SessionStatus st = session.poll();
        expect_true(st != SessionStatus::ok, "oversized frame rejected");
        expect_true(session.state() == ConnState::closed, "session closed on bad frame");
    }
}

// --- 1.8 chunk transcoder -------------------------------------------------

namespace {

using SectionStates = std::array<std::vector<std::uint16_t>, k_java_sections_wire>;

// Sets one block state in a section using the 1.8 index (y<<8)|(z<<4)|x.
void set_state(SectionStates& sec, int s, int ly, int lz, int lx,
               std::uint8_t id, std::uint8_t meta) {
    if (sec[s].empty()) sec[s].assign(k_java_section_blocks, 0);
    sec[s][(ly << 8) | (lz << 4) | lx] =
        static_cast<std::uint16_t>((static_cast<unsigned>(id) << 4) | (meta & 0xF));
}

// Serializes one 1.8 chunk-column body in the REAL grouped layout:
// all LE-u16 block arrays, then all block-light, then all sky-light, then
// biomes. `mask` decides which sections are present.
std::vector<std::uint8_t> build_grouped_body(std::uint16_t mask, const SectionStates& sec,
                                             bool sky, bool full,
                                             const std::uint8_t* biomes256) {
    std::vector<std::uint8_t> body;
    const auto put16le = [&](std::uint16_t v) {
        body.push_back(static_cast<std::uint8_t>(v & 0xFF));
        body.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    };

    for (int s = 0; s < k_java_sections_wire; ++s) {
        if (((mask >> s) & 1U) == 0U) continue;
        for (int i = 0; i < k_java_section_blocks; ++i) {
            const std::uint16_t st = sec[s].empty() ? 0 : sec[s][i];
            put16le(st);
        }
    }
    for (int s = 0; s < k_java_sections_wire; ++s)
        if ((mask >> s) & 1U) body.insert(body.end(), k_java_nibble_bytes, 0);  // block light
    if (sky)
        for (int s = 0; s < k_java_sections_wire; ++s)
            if ((mask >> s) & 1U) body.insert(body.end(), k_java_nibble_bytes, 0);  // sky light
    if (full && biomes256 != nullptr)
        body.insert(body.end(), biomes256, biomes256 + k_cd_biomes_size);
    return body;
}

}  // namespace

void test_chunk_decode() {
    // Marker A (section 0): lx=1,lz=2,ly=3 -> bi=801 (odd y -> high nibble).
    const int colA = (1 << 4) | 2;  // lx*16 + lz = 18
    // Marker B (section 1, world y=16): lx=0,lz=0,ly=0.
    const int colB = 0;
    // Marker C (section 1, world y=26): lx=2,lz=1,ly=10 -> col=33.
    const int colC = (2 << 4) | 1;

    SectionStates sec{};
    set_state(sec, 0, 3, 2, 1, 125, 5);   // 125 -> remapped 157, meta 5
    set_state(sec, 1, 0, 0, 0, 1, 0);     // stone at y16
    set_state(sec, 1, 10, 1, 2, 5, 2);    // planks id5 meta2 at y26
    set_state(sec, 8, 0, 0, 0, 1, 0);     // above engine height: consumed, not stored

    std::uint8_t biomes[k_cd_biomes_size]{};
    biomes[5] = 3;

    // --- S21 full ground-up chunk, mask bits 0,1,8 (0x0103) ---
    const std::uint16_t mask = 0x0103;
    std::vector<std::uint8_t> body = build_grouped_body(mask, sec, true, true, biomes);

    ByteWriter w;
    w.write_i32(7);
    w.write_i32(-9);
    w.write_bool(true);
    w.write_u16(mask);
    w.write_varint(static_cast<std::int32_t>(body.size()));
    w.write_bytes(body.data(), body.size());

    ChunkData cd;
    expect_true(decode_map_chunk(w.data(), w.size(), cd, true) == ChunkDataError::ok,
                "S21 grouped decode ok");
    expect_true(cd.chunk_x == 7 && cd.chunk_z == -9, "S21 coords");
    expect_true(cd.full_chunk && cd.sky_light, "S21 full + sky");
    expect_true(cd.wire_mask == 0x0103 && cd.stored_mask == 0x0003,
                "mask clamped to 8 sections");
    expect_true(cd.has_biomes && cd.biomes[5] == 3, "S21 biomes (alignment across regions)");
    expect_true(cd.blocks[colA * k_cd_column_blocks + 3] == 157, "A: id remapped 125->157");
    expect_true(((cd.data[colA * k_cd_column_nibbles + (3 >> 1)] >> 4) & 0x0F) == 5,
                "A: metadata high nibble");
    expect_true(cd.blocks[colB * k_cd_column_blocks + 16] == 1, "B: section1 block at y16");
    expect_true((cd.data[colB * k_cd_column_nibbles + (16 >> 1)] & 0x0F) == 0,
                "B: metadata low nibble");
    expect_true(cd.blocks[colC * k_cd_column_blocks + 26] == 5, "C: section1 block at y26");
    expect_true((cd.data[colC * k_cd_column_nibbles + (26 >> 1)] & 0x0F) == 2,
                "C: metadata low nibble");

    // --- S21 partial (ground-up=false): no biomes, only section 0 ---
    std::vector<std::uint8_t> partial_body =
        build_grouped_body(0x0001, sec, true, false, nullptr);
    ByteWriter w2;
    w2.write_i32(0);
    w2.write_i32(0);
    w2.write_bool(false);
    w2.write_u16(0x0001);
    w2.write_varint(static_cast<std::int32_t>(partial_body.size()));
    w2.write_bytes(partial_body.data(), partial_body.size());
    ChunkData partial;
    expect_true(decode_map_chunk(w2.data(), w2.size(), partial, true) == ChunkDataError::ok,
                "S21 partial decode ok");
    expect_true(!partial.full_chunk && !partial.has_biomes, "partial has no biomes");
    expect_true(partial.blocks[colA * k_cd_column_blocks + 3] == 157, "partial block present");

    // --- S26 Map Chunk Bulk: sky bool + count + metadata[] + raw bodies ---
    // Two columns back-to-back, no per-column length prefix.
    SectionStates sec2{};
    set_state(sec2, 0, 0, 0, 0, 1, 0);  // column (-4,5) marker at y0
    std::vector<std::uint8_t> body1 = build_grouped_body(0x0003, sec, true, true, biomes);
    std::vector<std::uint8_t> body2 = build_grouped_body(0x0001, sec2, true, true, biomes);

    ByteWriter b;
    b.write_bool(true);
    b.write_varint(2);
    b.write_i32(1);
    b.write_i32(2);
    b.write_u16(0x0003);
    b.write_i32(-4);
    b.write_i32(5);
    b.write_u16(0x0001);
    b.write_bytes(body1.data(), body1.size());
    b.write_bytes(body2.data(), body2.size());

    std::vector<ChunkData> bulk;
    expect_true(decode_map_chunk_bulk(b.data(), b.size(), bulk) == ChunkDataError::ok,
                "S26 bulk decode ok");
    expect_true(bulk.size() == 2, "two bulk columns");
    if (bulk.size() == 2) {
        expect_true(bulk[0].chunk_x == 1 && bulk[0].chunk_z == 2, "bulk[0] coords");
        expect_true(bulk[0].full_chunk && bulk[0].has_biomes, "bulk[0] full + biomes");
        expect_true(bulk[0].blocks[colA * k_cd_column_blocks + 3] == 157, "bulk[0] marker A");
        expect_true(bulk[0].blocks[colC * k_cd_column_blocks + 26] == 5, "bulk[0] marker C");
        expect_true(bulk[1].chunk_x == -4 && bulk[1].chunk_z == 5, "bulk[1] coords");
        expect_true(bulk[1].blocks[0] == 1, "bulk[1] marker at y0");
    }

    // --- Truncated input is an error, never UB ---
    ChunkData bad;
    expect_true(decode_map_chunk(w.data(), 8, bad, true) == ChunkDataError::truncated,
                "truncated chunk rejected");
    // Full header but body cut before the declared section arrays.
    expect_true(decode_map_chunk(w.data(), 12, bad, true) == ChunkDataError::truncated,
                "short chunk body rejected");
}

void test_session_chunk_event() {
    auto* raw = new ScriptedTransport();
    Proto47Session session{std::unique_ptr<ITransport>(raw)};
    SessionConfig cfg;
    session.connect(cfg);

    ByteWriter login;
    login.write_string("u");
    login.write_string("p");
    raw->in = make_frame(0x02, login);
    session.poll();
    drain_events(session);

    const std::vector<std::uint8_t> payload = {9, 8, 7, 6, 5};
    ByteWriter chunk_payload;
    chunk_payload.write_bytes(payload.data(), payload.size());
    raw->in = make_frame(0x21, chunk_payload);
    session.poll();

    bool found = false;
    const auto evs = drain_events(session);
    for (const SessionEvent& e : evs) {
        if (e.kind != SessionEventKind::chunk_data) continue;
        found = true;
        expect_true(e.value == 0x21, "chunk event id 0x21");
        expect_true(e.raw == payload, "chunk event carries raw payload");
    }
    expect_true(found, "session emits chunk_data event");
}

void test_session_transaction_and_click_codec() {
    auto* raw = new ScriptedTransport();
    Proto47Session session{std::unique_ptr<ITransport>(raw)};
    SessionConfig cfg;
    cfg.username = "Tx";
    session.connect(cfg);

    ByteWriter login;
    login.write_string("uuid");
    login.write_string("Tx");
    raw->in = make_frame(0x02, login);
    session.poll();
    drain_events(session);

    ByteWriter join;
    join.write_i32(7);
    join.write_u8(0);
    join.write_i8(0);
    join.write_u8(1);
    join.write_u8(2);
    join.write_string("default");
    join.write_bool(false);
    raw->in = make_frame(0x01, join);
    session.poll();
    drain_events(session);

    // S32 rejected verdict is exposed as an event; the session itself no
    // longer echoes it. RemoteClient owns the 1.8 C0F accepted=true reply.
    raw->sent.clear();
    ByteWriter rejected;
    rejected.write_u8(9);
    rejected.write_i16(1234);
    rejected.write_bool(false);
    raw->in = make_frame(0x32, rejected);
    expect_true(session.poll() == SessionStatus::ok, "poll rejected S32");
    auto evs = drain_events(session);
    expect_true(evs.size() == 1 &&
                    evs[0].kind == SessionEventKind::confirm_transaction &&
                    evs[0].confirmTransaction.window_id == 9 &&
                    evs[0].confirmTransaction.action_id == 1234 &&
                    !evs[0].confirmTransaction.accepted,
                "rejected S32 decoded");
    expect_true(raw->sent.empty(), "session does not auto-echo S32");

    // Accepted verdicts are also events and need no reply.
    ByteWriter accepted;
    accepted.write_u8(0);
    accepted.write_i16(1235);
    accepted.write_bool(true);
    raw->in = make_frame(0x32, accepted);
    session.poll();
    evs = drain_events(session);
    expect_true(evs.size() == 1 && evs[0].confirmTransaction.accepted,
                "accepted S32 decoded");
    expect_true(raw->sent.empty(), "accepted S32 needs no C0F");

    // C0F policy packet: same ids, accepted forced true.
    const auto c0f = encode_confirm_transaction({9, 1234, true});
    const auto c0f_peek = peek_packet_frame(c0f.data(), c0f.size());
    ByteReader c0f_r(c0f.data() + c0f_peek.header_bytes, c0f_peek.body_bytes);
    expect_true(c0f_r.read_varint().value == 0x0F, "C0F id");
    expect_true(c0f_r.read_u8().value == 9, "C0F window");
    expect_true(c0f_r.read_i16().value == 1234, "C0F action");
    expect_true(c0f_r.read_bool().value, "C0F accepted true");
    expect_true(c0f_r.at_end(), "C0F end");

    // Mode-4 drop clicks carry an EMPTY clicked slot even though the hovered
    // slot contains an item; the action id is encoded as supplied.
    ClickWindowPacket click;
    click.window_id = 3;
    click.slot = 17;
    click.button = 0;
    click.action_id = 42;
    click.mode = 4;
    click.clicked = SlotData{};
    const auto c0e = encode_click_window(click);
    const auto c0e_peek = peek_packet_frame(c0e.data(), c0e.size());
    ByteReader c0e_r(c0e.data() + c0e_peek.header_bytes, c0e_peek.body_bytes);
    expect_true(c0e_r.read_varint().value == 0x0E, "C0E id");
    expect_true(c0e_r.read_u8().value == 3, "C0E window");
    expect_true(c0e_r.read_i16().value == 17, "C0E slot");
    expect_true(c0e_r.read_u8().value == 0, "C0E button");
    expect_true(c0e_r.read_i16().value == 42, "C0E action");
    expect_true(c0e_r.read_u8().value == 4, "C0E mode drop");
    expect_true(c0e_r.read_i16().value == -1, "C0E drop clicked item empty");
    expect_true(c0e_r.at_end(), "C0E drop end");

    // C11 Enchant Item: window + option byte.
    const auto c11 = encode_enchant_item(4, 2);
    const auto c11_peek = peek_packet_frame(c11.data(), c11.size());
    ByteReader c11_r(c11.data() + c11_peek.header_bytes, c11_peek.body_bytes);
    expect_true(c11_r.read_varint().value == 0x11, "C11 id");
    expect_true(c11_r.read_u8().value == 4, "C11 window");
    expect_true(c11_r.read_u8().value == 2, "C11 option");
    expect_true(c11_r.at_end(), "C11 end");

    // 1.8 anvil rename is a C17 plugin message on MC|ItemName with a String
    // payload; villager trade selection uses an Int payload on MC|TrSel.
    const auto c17_name = encode_plugin_message_string("MC|ItemName", "Excalibur");
    const auto c17n_peek = peek_packet_frame(c17_name.data(), c17_name.size());
    ByteReader c17n_r(c17_name.data() + c17n_peek.header_bytes, c17n_peek.body_bytes);
    expect_true(c17n_r.read_varint().value == 0x17, "C17 name id");
    expect_true(c17n_r.read_string().value == "MC|ItemName", "C17 name channel");
    expect_true(c17n_r.read_string().value == "Excalibur", "C17 name payload");
    expect_true(c17n_r.at_end(), "C17 name end");

    // 1.8 beacon selection is MC|Beacon with two ints (primary, secondary).
    const auto c17_beacon = encode_plugin_message_two_ints("MC|Beacon", 1, 10);
    const auto c17b_peek = peek_packet_frame(c17_beacon.data(), c17_beacon.size());
    ByteReader c17b_r(c17_beacon.data() + c17b_peek.header_bytes, c17b_peek.body_bytes);
    expect_true(c17b_r.read_varint().value == 0x17, "C17 beacon id");
    expect_true(c17b_r.read_string().value == "MC|Beacon", "C17 beacon channel");
    expect_true(c17b_r.read_i32().value == 1, "C17 beacon primary");
    expect_true(c17b_r.read_i32().value == 10, "C17 beacon secondary");
    expect_true(c17b_r.at_end(), "C17 beacon end");

    // 1.8 villager trade selection is MC|TrSel with one int.
    const auto c17_trade = encode_plugin_message_int("MC|TrSel", 2);
    const auto c17t_peek = peek_packet_frame(c17_trade.data(), c17_trade.size());
    ByteReader c17t_r(c17_trade.data() + c17t_peek.header_bytes, c17t_peek.body_bytes);
    expect_true(c17t_r.read_varint().value == 0x17, "C17 trade id");
    expect_true(c17t_r.read_string().value == "MC|TrSel", "C17 trade channel");
    expect_true(c17t_r.read_i32().value == 2, "C17 trade index");
    expect_true(c17t_r.at_end(), "C17 trade end");

    // MC|TrList payload decode (1.8).
    {
        ByteWriter w(64);
        w.write_i32(5);  // window id
        w.write_u8(1);   // trade count
        w.write_i16(-1); // input1 empty
        w.write_i16(-1); // output empty
        w.write_bool(false); // no second item
        w.write_bool(false); // not disabled
        w.write_i32(1);      // uses
        w.write_i32(7);      // max uses
        ByteReader r(w.data(), w.size());
        const auto tl = decode_trade_list(r);
        expect_true(tl.ok(), "trade list decode");
        expect_true(tl.value.window_id == 5, "trade list window");
        expect_true(tl.value.trades.size() == 1, "trade list count");
        expect_true(tl.value.trades[0].uses == 1, "trade uses");
        expect_true(tl.value.trades[0].max_uses == 7, "trade max uses");
        expect_true(!tl.value.trades[0].has_second, "trade no second");
    }
}

void test_client_settings_movement() {
    using namespace och::net;
    using namespace och::net::proto47;

    // C15 Client Settings default wire layout (exactly five fields).
    const auto cs = encode_client_settings(ClientSettingsPacket{});
    const auto pk = peek_packet_frame(cs.data(), cs.size());
    expect_true(pk.error == WireError::ok && pk.complete, "C15 frame peek");
    ByteReader r(cs.data() + pk.header_bytes, pk.body_bytes);
    expect_true(r.read_varint().value == 0x15, "C15 packet id 0x15");
    expect_true(r.read_string().value == "en_US", "C15 locale");
    expect_true(r.read_i8().value == 6, "C15 view distance 6");
    expect_true(r.read_i8().value == 0, "C15 chat mode 0");
    expect_true(r.read_bool().value == true, "C15 chat colors");
    expect_true(r.read_u8().value == 0x7F, "C15 skin mask 0x7f");
    expect_true(r.at_end(), "C15 no trailing bytes");

    ClientSettingsPacket custom;
    custom.locale = "pt_BR";
    custom.view_distance = 7;
    custom.chat_mode = 2;
    custom.chat_colors = false;
    custom.displayed_skin_parts = 0x01;
    const auto cs2 = encode_client_settings(custom);
    const auto pk2 = peek_packet_frame(cs2.data(), cs2.size());
    ByteReader r2(cs2.data() + pk2.header_bytes, pk2.body_bytes);
    (void)r2.read_varint();
    expect_true(r2.read_string().value == "pt_BR", "C15 custom locale");
    expect_true(r2.read_i8().value == 7, "C15 custom view");
    expect_true(r2.read_i8().value == 2, "C15 custom chat mode");
    expect_true(r2.read_bool().value == false, "C15 custom colors");
    expect_true(r2.read_u8().value == 0x01, "C15 custom mask");
    expect_true(r2.at_end(), "C15 custom end");

    // C06 Player Position & Look: feet doubles, float yaw/pitch, ground bool.
    PlayerPosLookPacket m;
    m.x = -247.5;
    m.y = 84.0;
    m.z = 129.5;
    m.yaw = 12.5f;
    m.pitch = -30.0f;
    m.on_ground = true;
    const auto c06 = encode_player_pos_look(m);
    const auto pk6 = peek_packet_frame(c06.data(), c06.size());
    expect_true(pk6.error == WireError::ok && pk6.complete, "C06 frame peek");
    ByteReader r6(c06.data() + pk6.header_bytes, pk6.body_bytes);
    expect_true(r6.read_varint().value == 0x06, "C06 packet id");
    expect_true(r6.read_f64().value == -247.5, "C06 x");
    expect_true(r6.read_f64().value == 84.0, "C06 y is feet");
    expect_true(r6.read_f64().value == 129.5, "C06 z");
    expect_true(std::fabs(r6.read_f32().value - 12.5f) < 1e-4f, "C06 yaw");
    expect_true(std::fabs(r6.read_f32().value - (-30.0f)) < 1e-4f, "C06 pitch");
    expect_true(r6.read_bool().value == true, "C06 on ground");
    expect_true(r6.at_end(), "C06 end");

    // Pitch sign: engine +up <-> protocol +down.
    expect_true(engine_pitch_to_proto(30.0f) == -30.0f, "pitch engine->proto");
    expect_true(proto_pitch_to_engine(-45.0f) == 45.0f, "pitch proto->engine");

    // Absolute S08 ignores flags; protocol pitch converts to engine sign.
    MotionPose cur{1.0, 64.0, 1.0, 10.0f, 5.0f};
    MotionPose abs = resolve_teleport(10.5, 80.0, -20.25, 90.0f, -15.0f, 0, cur);
    expect_true(abs.x == 10.5 && abs.y == 80.0 && abs.z == -20.25,
                "tp absolute xyz");
    expect_true(abs.yaw == 90.0f, "tp absolute yaw");
    expect_true(abs.pitch == 15.0f, "tp absolute pitch -> engine");

    // Relative flags add to the current pose; relative pitch delta is applied
    // in protocol space (current engine 5 -> proto -5; -10 -> -15 -> eng +15).
    MotionPose rel = resolve_teleport(
        2.0, 1.0, -3.0, 90.0f, -10.0f,
        TP_FLAG_REL_X | TP_FLAG_REL_Y | TP_FLAG_REL_Z | TP_FLAG_REL_YAW |
            TP_FLAG_REL_PITCH,
        cur);
    expect_true(rel.x == 3.0 && rel.y == 65.0 && rel.z == -2.0,
                "tp relative xyz");
    expect_true(rel.yaw == 100.0f, "tp relative yaw");
    expect_true(std::fabs(rel.pitch - 15.0f) < 1e-5f, "tp relative pitch");
}

void test_block_interaction() {
    using namespace och::net;
    using namespace och::net::proto47;

    // Engine F_* (LEFT,RIGHT,DOWN,TOP,BACK,FORWARD) -> protocol face order.
    expect_true(engine_face_to_proto(2) == 0, "face DOWN -> 0");
    expect_true(engine_face_to_proto(3) == 1, "face TOP -> 1");
    expect_true(engine_face_to_proto(4) == 2, "face BACK(-Z) -> NORTH 2");
    expect_true(engine_face_to_proto(5) == 3, "face FORWARD(+Z) -> SOUTH 3");
    expect_true(engine_face_to_proto(0) == 4, "face LEFT(-X) -> WEST 4");
    expect_true(engine_face_to_proto(1) == 5, "face RIGHT(+X) -> EAST 5");
    expect_true(engine_face_to_proto(99) == 0, "face out of range clamps");

    expect_true(cursor_to_proto(0.5f) == 8, "cursor mid -> 8");
    expect_true(cursor_to_proto(0.0f) == 0, "cursor min -> 0");
    expect_true(cursor_to_proto(1.0f) == 15, "cursor max -> 15");
    expect_true(cursor_to_proto(-2.0f) == 0, "cursor below clamps");
    expect_true(cursor_to_proto(9.0f) == 15, "cursor above clamps");

    // C07 Player Digging: VarInt status, packed position, u8 face.
    PlayerDiggingPacket dig;
    dig.status = DigStatus::finished_destroy;  // ordinal 2
    dig.pos = BlockPos{10, 65, -20};
    dig.face = 2;  // NORTH
    const auto c07 = encode_player_digging(dig);
    const auto pk7 = peek_packet_frame(c07.data(), c07.size());
    expect_true(pk7.error == WireError::ok && pk7.complete, "C07 frame");
    ByteReader r7(c07.data() + pk7.header_bytes, pk7.body_bytes);
    expect_true(r7.read_varint().value == 0x07, "C07 packet id");
    expect_true(r7.read_varint().value == 2, "C07 status finished");
    const auto dp = r7.read_block_pos();
    expect_true(dp.ok() && dp.value == (BlockPos{10, 65, -20}), "C07 pos");
    expect_true(r7.read_u8().value == 2, "C07 face");
    expect_true(r7.at_end(), "C07 no trailing bytes");

    PlayerDiggingPacket dig0;
    dig0.status = DigStatus::started_destroy;  // ordinal 0
    const auto c07b = encode_player_digging(dig0);
    const auto pk7b = peek_packet_frame(c07b.data(), c07b.size());
    ByteReader r7b(c07b.data() + pk7b.header_bytes, pk7b.body_bytes);
    (void)r7b.read_varint();
    expect_true(r7b.read_varint().value == 0, "C07 started ordinal 0");

    // C08 Block Placement with a simple held block Slot.
    BlockPlacementPacket place;
    place.pos = BlockPos{11, 64, -20};
    place.face = 1;  // UP
    place.held.block_id = 1;
    place.held.count = 3;
    place.held.damage = 0;
    place.cursor_x = 8;
    place.cursor_y = 0;
    place.cursor_z = 8;
    const auto c08 = encode_block_placement(place);
    const auto pk8 = peek_packet_frame(c08.data(), c08.size());
    expect_true(pk8.error == WireError::ok && pk8.complete, "C08 frame");
    ByteReader r8(c08.data() + pk8.header_bytes, pk8.body_bytes);
    expect_true(r8.read_varint().value == 0x08, "C08 packet id");
    const auto pp = r8.read_block_pos();
    expect_true(pp.ok() && pp.value == (BlockPos{11, 64, -20}), "C08 pos");
    expect_true(r8.read_u8().value == 1, "C08 face");
    expect_true(r8.read_i16().value == 1, "C08 slot id");
    expect_true(r8.read_u8().value == 3, "C08 slot count");
    expect_true(r8.read_i16().value == 0, "C08 slot damage");
    expect_true(r8.read_u8().value == 0, "C08 slot NBT end");
    expect_true(r8.read_u8().value == 8, "C08 cursor x");
    expect_true(r8.read_u8().value == 0, "C08 cursor y");
    expect_true(r8.read_u8().value == 8, "C08 cursor z");
    expect_true(r8.at_end(), "C08 no trailing bytes");

    // Empty hand encodes just i16 -1 before the three cursor bytes.
    BlockPlacementPacket empty;
    empty.pos = BlockPos{0, 64, 0};
    empty.held = SlotData{};
    const auto c08e = encode_block_placement(empty);
    const auto pk8e = peek_packet_frame(c08e.data(), c08e.size());
    ByteReader r8e(c08e.data() + pk8e.header_bytes, pk8e.body_bytes);
    (void)r8e.read_varint();
    (void)r8e.read_block_pos();
    (void)r8e.read_u8();
    expect_true(r8e.read_i16().value == -1, "C08 empty slot id -1");
    expect_true(r8e.read_u8().value == 0, "C08 empty cursor x");
    expect_true(r8e.read_u8().value == 0, "C08 empty cursor y");
    expect_true(r8e.read_u8().value == 0, "C08 empty cursor z");
    expect_true(r8e.at_end(), "C08 empty end");
}

void test_player_name_normalization() {
    char name[PLAYER_NAME_MAX + 1];

    normalizePlayerName(name, sizeof(name), "Ramiro");
    expect_true(std::strcmp(name, "Ramiro") == 0, "name keeps valid chars");

    normalizePlayerName(name, sizeof(name), "  Ramiro R!  ");
    expect_true(std::strcmp(name, "Ramiro_R_") == 0,
                "name trims edges and replaces space/punctuation");

    normalizePlayerName(name, sizeof(name), "abc-def");
    expect_true(std::strcmp(name, "abc_def") == 0, "dash becomes underscore");

    normalizePlayerName(name, sizeof(name), "abcdefghijklmnopqrstuvwxyz");
    expect_true(std::strlen(name) == PLAYER_NAME_MAX &&
                    std::strcmp(name, "abcdefghijklmnop") == 0,
                "name truncates to 16 chars");

    normalizePlayerName(name, sizeof(name), "???");
    expect_true(std::strcmp(name, "___") == 0, "ASCII punctuation is replaced");

    normalizePlayerName(name, sizeof(name), "");
    expect_true(std::strcmp(name, "Player") == 0, "empty name falls back");

    normalizePlayerName(name, sizeof(name), nullptr);
    expect_true(std::strcmp(name, "Player") == 0, "null name falls back");

    // UTF-8 accented bytes are unsupported by the engine's font encoding and
    // are skipped, leaving the ASCII prefix.
    normalizePlayerName(name, sizeof(name), "Jos\u00e9");
    expect_true(std::strcmp(name, "Jos") == 0, "non-ASCII bytes are skipped");
}

}  // namespace

}  // namespace

void test_chat_and_metadata_regressions() {
    // UTF-8 section sign + format code must remove exactly the two
    // formatting bytes, never the first content character (regression:
    // "§aHello" decoded to "ello").
    const std::string utf8_section = "\xC2\xA7" "aHello";
    expect_true(chat_json_to_plain(utf8_section) == "Hello",
                "utf8 section code does not eat next char");
    expect_true(chat_json_to_plain("\xA7" "aHello") == "Hello",
                "latin1 section code does not eat next char");

    // A long extra[] array must parse: the JSON depth counter used to
    // increment without ever decrementing and rejected >48 nested values.
    std::string deep = "{\"text\":\"x\",\"extra\":[";
    for (int i = 0; i < 60; ++i) {
        if (i) deep += ',';
        deep += "\"s\"";
    }
    deep += "]}";
    const std::string deep_out = chat_json_to_plain(deep);
    expect_true(deep_out.size() == 1 + 60, "long chat extra array fully parsed");

    // S1C Entity Metadata: flags byte (idx0), ItemEntity slot (idx10),
    // XP orb value (idx7), terminator 0x7F.
    ByteWriter mw;
    mw.write_varint(77);
    mw.write_u8((0 << 5) | 0);   // index 0, type 0 (byte flags)
    mw.write_u8(0x01);           // burning
    mw.write_u8((5 << 5) | 10);  // index 10, type 5 (slot)
    mw.write_i16(260);           // diamond id
    mw.write_u8(3);              // count
    mw.write_u16(7);             // damage
    mw.write_u8(0);              // no NBT
    mw.write_u8((2 << 5) | 7);   // index 7, type 2 (int)
    mw.write_i32(42);            // XP value
    mw.write_u8(0x7F);
    ByteReader mr(mw.data(), mw.size());
    const auto md = decode_entity_metadata(mr);
    expect_true(md.ok() && md.value.entity_id == 77 && md.value.entries.size() == 3,
                "entity metadata decodes 3 entries");
    if (md.ok() && md.value.entries.size() == 3) {
        expect_true(md.value.entries[0].index == 0 && md.value.entries[0].int_value == 1,
                    "metadata flags entry");
        expect_true(md.value.entries[1].index == 10 &&
                    md.value.entries[1].slot_value.block_id == 260 &&
                    md.value.entries[1].slot_value.count == 3 &&
                    md.value.entries[1].slot_value.damage == 7,
                    "metadata item slot entry");
        expect_true(md.value.entries[2].index == 7 && md.value.entries[2].int_value == 42,
                    "metadata xp value entry");
    }
}

// The relay transport yields with the platform sleep helper; the host unit
// binary does not link a platform backend, so provide the PC implementation.
#if defined(PLATFORM_PC)
#include <unistd.h>
void sysSleepUs(unsigned int us) { ::usleep(static_cast<useconds_t>(us)); }
#endif

#ifndef CHECK
#define CHECK(cond) expect_true((cond), "CHECK failed: " #cond)
#endif

void test_master_room_and_relay() {
    using namespace och::net;
    using namespace och::net::master;

    RoomTarget t;
    CHECK(classify_target("192.168.1.20:25565", &t) == TargetKind::Direct);
    CHECK(!t.relay);
    CHECK(t.hostport == "192.168.1.20:25565");

    TargetKind k = classify_target("k7p2qa@192.168.1.20:25601", &t);
    CHECK(k == TargetKind::Master);
    CHECK(t.relay);
    CHECK(t.code == "K7P2QA");
    CHECK(t.password.empty());
    CHECK(t.hostport == "192.168.1.20:25601");

    CHECK(classify_target("K7P2QA:secret pw@10.0.0.1:25601", &t) == TargetKind::Master);
    CHECK(t.code == "K7P2QA");
    CHECK(t.password == "secret pw");

    CHECK(classify_target("BADCODE@10.0.0.1:25601", &t) == TargetKind::Invalid);
    CHECK(classify_target("K7P2QA@", &t) == TargetKind::Invalid);
    CHECK(valid_code("K7P2QA"));
    CHECK(!valid_code("K0P2QA"));

    const std::string hello = build_guest_greeting({"K7P2QA", "p\"w"});
    CHECK(hello.rfind("OCHM1 ", 0) == 0);
    CHECK(hello.find("\"code\":\"K7P2QA\"") != std::string::npos);
    CHECK(hello.find("p\\\"w") != std::string::npos);

    Reply ok = parse_reply("OCHR1 {\"ok\":true,\"state\":\"paired\",\"room\":\"K7P2QA\"}");
    CHECK(ok.ok && ok.paired);
    Reply bad = parse_reply("OCHR1 {\"ok\":false,\"error\":\"wrong_password\"}");
    CHECK(!bad.ok && bad.error == "wrong_password");

    // --- Decorator with a scripted base transport ---
    class ScriptedBase : public ITransport {
    public:
        NetStatus connect(std::string_view, std::uint16_t) override {
            connected = true;
            return NetStatus::ok;
        }
        void disconnect() noexcept override { connected = false; }
        bool is_connected() const noexcept override { return connected; }
        NetStatus send_all(const std::uint8_t* d, std::size_t n) override {
            sent.append(reinterpret_cast<const char*>(d), n);
            return NetStatus::ok;
        }
        RecvResult recv_some(std::uint8_t* dst, std::size_t max) override {
            if (pos >= incoming.size()) return {0, NetStatus::would_block};
            const std::size_t n = std::min(max, incoming.size() - pos);
            std::memcpy(dst, incoming.data() + pos, n);
            pos += n;
            return {n, NetStatus::ok};
        }
        bool connected = false;
        std::string sent;
        std::string incoming;
        std::size_t pos = 0;
    };

    auto* base = new ScriptedBase();
    base->incoming = "OCHR1 {\"ok\":true,\"state\":\"paired\"}\nP47BYTES";
    MasterRelayTransport relay(std::unique_ptr<ITransport>(base), {"K7P2QA", ""});
    CHECK(relay.connect("127.0.0.1", 25601) == NetStatus::ok);
    CHECK(base->sent.find("OCHM1") != std::string::npos);

    std::uint8_t buf[64];
    RecvResult rr = relay.recv_some(buf, sizeof(buf));
    CHECK(rr.bytes == 8);
    CHECK(std::memcmp(buf, "P47BYTES", 8) == 0);
    rr = relay.recv_some(buf, sizeof(buf));  // drained prefix -> base would_block
    CHECK(rr.status == NetStatus::would_block);

    auto* base2 = new ScriptedBase();
    base2->incoming = "OCHR1 {\"ok\":false,\"error\":\"room_full\"}\n";
    MasterRelayTransport relay2(std::unique_ptr<ITransport>(base2), {"K7P2QA", ""});
    CHECK(relay2.connect("127.0.0.1", 25601) == NetStatus::connect_failed);
    CHECK(relay2.last_room_error() == "room_full");
}

void test_master_directory_parse() {
    using namespace och::net::master;
    const char* body =
        "{\"rooms\":["
        "{\"code\":\"K7P2QA\",\"name\":\"Mundo R\",\"players\":2,\"maxPlayers\":4,"
        "\"protocol\":47,\"platform\":\"3DS\",\"gameVersion\":\"1.8.8\","
        "\"hasPassword\":false,\"createdAt\":123},"
        "{\"code\":\"ZZ99AA\",\"name\":\"Priv\",\"players\":1,\"maxPlayers\":8,"
        "\"protocol\":47,\"platform\":\"PC\",\"gameVersion\":\"1.8.8\","
        "\"hasPassword\":true}"
        "]}";
    std::vector<MasterRoomInfo> rooms;
    CHECK(parse_rooms_json(body, &rooms));
    CHECK(rooms.size() == 2);
    CHECK(rooms[0].code == "K7P2QA");
    CHECK(rooms[0].name == "Mundo R");
    CHECK(rooms[0].players == 2);
    CHECK(rooms[0].max_players == 4);
    CHECK(rooms[0].protocol == 47);
    CHECK(rooms[0].platform == "3DS");
    CHECK(!rooms[0].has_password);
    CHECK(rooms[1].code == "ZZ99AA");
    CHECK(rooms[1].has_password);
    CHECK(rooms[1].game_version == "1.8.8");

    std::vector<MasterRoomInfo> none;
    CHECK(!parse_rooms_json("{\"nope\":1}", &none));
    CHECK(parse_rooms_json("{\"rooms\":[]}", &none));
    CHECK(none.empty());
}

// ---- server-side Protocol 47 session (H1) ----

namespace {

struct SrvLoopTransport : public ITransport {
    std::string in;
    std::string sent;
    std::size_t pos = 0;
    bool up = true;

    NetStatus connect(std::string_view, std::uint16_t) override {
        up = true;
        return NetStatus::ok;
    }
    void disconnect() noexcept override { up = false; }
    bool is_connected() const noexcept override { return up; }
    NetStatus send_all(const std::uint8_t* d, std::size_t n) override {
        if (up) sent.append(reinterpret_cast<const char*>(d), n);
        return NetStatus::ok;
    }
    RecvResult recv_some(std::uint8_t* dst, std::size_t max) override {
        if (!up) return {0, NetStatus::disconnected};
        if (pos >= in.size()) return {0, NetStatus::would_block};
        const std::size_t n = std::min(max, in.size() - pos);
        std::memcpy(dst, in.data() + pos, n);
        pos += n;
        return {n, NetStatus::ok};
    }
    void feed(const std::vector<std::uint8_t>& f) {
        in.append(reinterpret_cast<const char*>(f.data()), f.size());
    }
};

struct CapFrame {
    std::int32_t id = 0;
    std::vector<std::uint8_t> payload;
};

std::vector<CapFrame> split_server_frames(const std::string& s) {
    std::vector<CapFrame> out;
    std::size_t off = 0;
    while (off < s.size()) {
        const FramePeekResult pk = peek_packet_frame(
            reinterpret_cast<const std::uint8_t*>(s.data()) + off, s.size() - off);
        if (pk.error != WireError::ok || !pk.complete) break;
        const std::size_t total = pk.header_bytes + pk.body_bytes;
        const std::uint8_t* body =
            reinterpret_cast<const std::uint8_t*>(s.data()) + off + pk.header_bytes;
        ByteReader idr(body, pk.body_bytes);
        const auto id = idr.read_varint();
        out.push_back({id.value,
                       std::vector<std::uint8_t>(body + idr.position(),
                                                body + pk.body_bytes)});
        off += total;
    }
    return out;
}

}  // namespace

void test_server_session_login_status_play() {
    using namespace och::net;
    using namespace och::net::proto47;
    using namespace och::net::srv;

    // ---- login -> play + clientbound encoders round-trip ----
    auto* loop = new SrvLoopTransport();
    ServerSession sess{std::unique_ptr<ITransport>(loop)};

    HandshakePacket hs{};
    hs.protocol_version = 47;
    hs.server_address = "127.0.0.1";
    hs.server_port = 25565;
    hs.next_state = ConnState::login;
    loop->feed(encode_handshake(hs));
    loop->feed(encode_login_start("Ramiro"));

    std::vector<InEvent> ev;
    sess.pump(ev);
    bool got_hs = false, got_login = false;
    for (const auto& e : ev) {
        if (e.kind == InEvent::Handshake) got_hs = true;
        if (e.kind == InEvent::LoginStart && e.text == "Ramiro") got_login = true;
    }
    CHECK(got_hs);
    CHECK(got_login);
    CHECK(sess.state() == ServerState::Login);

    const std::string uuid = deterministic_player_uuid("Ramiro");
    sess.send_login_success(uuid, "Ramiro");
    CHECK(sess.state() == ServerState::Play);

    JoinGamePacket j{};
    j.entity_id = 100;
    j.gamemode = 0;
    j.dimension = 0;
    j.difficulty = 1;
    j.max_players = 8;
    j.level_type = "default";
    j.reduced_debug_info = false;
    sess.send_join_game(j);
    sess.send_spawn_position(BlockPos{8, 64, 8});
    PlayerPosLookPacket pl{};
    pl.x = 8.5; pl.y = 64.0; pl.z = 8.5; pl.yaw = 0.0f; pl.pitch = 0.0f;
    sess.send_position_look(pl, 0);
    sess.send_keep_alive(1234);
    sess.send_chat("{\"text\":\"hi\"}", 0);
    UpdateHealthPacket hp{};
    hp.health = 20.0f; hp.food = 20; hp.saturation = 5.0f;
    sess.send_health(hp);
    sess.send_player_info_add(uuid, "Ramiro", 0, 5);

    const auto frames = split_server_frames(loop->sent);
    const std::vector<int> expected = {0x02, 0x01, 0x05, 0x08, 0x00, 0x02, 0x06, 0x38};
    CHECK(frames.size() == expected.size());
    for (std::size_t i = 0; i < expected.size() && i < frames.size(); ++i)
        CHECK(frames[i].id == expected[i]);

    {
        ByteReader r(frames[0].payload.data(), frames[0].payload.size());
        const auto v = decode_login_success(r);
        CHECK(v.ok() && v.value.username == "Ramiro" && v.value.uuid == uuid);
    }
    {
        ByteReader r(frames[1].payload.data(), frames[1].payload.size());
        const auto v = decode_join_game(r);
        CHECK(v.ok() && v.value.entity_id == 100 && v.value.max_players == 8 &&
              v.value.level_type == "default");
    }
    {
        ByteReader r(frames[2].payload.data(), frames[2].payload.size());
        const auto p = decode_spawn_position(r);
        CHECK(p.ok() && p.value.x == 8 && p.value.y == 64 && p.value.z == 8);
    }
    {
        ByteReader r(frames[3].payload.data(), frames[3].payload.size());
        const auto p = decode_clientbound_pos_look(r);
        CHECK(p.ok() && std::fabs(p.value.x - 8.5) < 1e-9 &&
              std::fabs(p.value.z - 8.5) < 1e-9);
    }
    {
        ByteReader r(frames[4].payload.data(), frames[4].payload.size());
        CHECK(decode_keep_alive(r).value == 1234);
    }
    {
        ByteReader r(frames[5].payload.data(), frames[5].payload.size());
        const auto c = decode_chat(r);
        CHECK(c.ok() && c.value.find("hi") != std::string::npos);
    }
    {
        ByteReader r(frames[6].payload.data(), frames[6].payload.size());
        CHECK(decode_update_health(r).value.food == 20);
    }
    {
        ByteReader r(frames[7].payload.data(), frames[7].payload.size());
        const auto pi = decode_player_list_item(r);
        CHECK(pi.ok() && pi.value.action == 0 && pi.value.entries.size() == 1 &&
              pi.value.entries[0].name == "Ramiro");
    }

    // ---- status/ping ----
    auto* loop2 = new SrvLoopTransport();
    ServerSession s2{std::unique_ptr<ITransport>(loop2)};
    HandshakePacket hs2{};
    hs2.protocol_version = 47;
    hs2.server_address = "";
    hs2.server_port = 25565;
    hs2.next_state = ConnState::status;
    loop2->feed(encode_handshake(hs2));
    std::vector<InEvent> ev2;
    s2.pump(ev2);
    CHECK(s2.state() == ServerState::Status);
    ByteWriter empty;
    loop2->feed(frame_packet(0x00, empty));  // status request
    ByteWriter pingw;
    pingw.write_i64(987654321LL);
    loop2->feed(frame_packet(0x01, pingw));  // status ping
    s2.pump(ev2);
    bool got_req = false, got_ping = false;
    std::int64_t ping_id = 0;
    for (const auto& e : ev2) {
        if (e.kind == InEvent::StatusRequest) got_req = true;
        if (e.kind == InEvent::Ping) { got_ping = true; ping_id = e.ping_id; }
    }
    CHECK(got_req && got_ping && ping_id == 987654321LL);
    s2.send_status_response("{\"version\":{\"protocol\":47}}");
    s2.send_pong(987654321LL);
    const auto f2 = split_server_frames(loop2->sent);
    CHECK(f2.size() == 2);
    {
        ByteReader r(f2[0].payload.data(), f2[0].payload.size());
        const auto s = r.read_string();
        CHECK(s.ok() && s.value.find("\"protocol\":47") != std::string::npos);
    }
    {
        ByteReader r(f2[1].payload.data(), f2[1].payload.size());
        CHECK(r.read_i64().value == 987654321LL);
    }

    // ---- inbound play packets via the real client encoders ----
    auto* loop3 = new SrvLoopTransport();
    ServerSession s3{std::unique_ptr<ITransport>(loop3)};
    loop3->feed(encode_handshake(hs));  // login-state handshake
    loop3->feed(encode_login_start("P"));
    std::vector<InEvent> pre;
    s3.pump(pre);
    s3.send_login_success(deterministic_player_uuid("P"), "P");

    ClientSettingsPacket cs{};
    cs.locale = "es_ES";
    cs.view_distance = 6;
    cs.chat_mode = 0;
    cs.chat_colors = true;
    cs.displayed_skin_parts = 127;
    loop3->feed(encode_client_settings(cs));
    loop3->feed(encode_chat("hola"));
    loop3->feed(encode_keep_alive(555));
    PlayerPosLookPacket mv{};
    mv.x = 1.5; mv.y = 65.0; mv.z = 2.5; mv.yaw = 90.0f; mv.pitch = 10.0f;
    mv.on_ground = true;
    loop3->feed(encode_player_pos_look(mv));
    loop3->feed(encode_client_status(ClientStatusPacket{0}));

    std::vector<InEvent> ev3;
    s3.pump(ev3);
    bool m_chat = false, m_ka = false, m_mv = false, m_set = false, m_st = false;
    for (const auto& e : ev3) {
        if (e.kind == InEvent::Chat && e.text == "hola") m_chat = true;
        if (e.kind == InEvent::KeepAlive && e.keepalive_id == 555) m_ka = true;
        if (e.kind == InEvent::Movement &&
            std::fabs(e.move.x - 1.5) < 1e-9 && e.on_ground)
            m_mv = true;
        if (e.kind == InEvent::ClientSettings && e.settings.locale == "es_ES" &&
            e.settings.view_distance == 6)
            m_set = true;
        if (e.kind == InEvent::ClientStatus && e.client_status.action == 0) m_st = true;
    }
    CHECK(m_chat && m_ka && m_mv && m_set && m_st);
}

void test_chunk_encode_roundtrip() {
    using namespace och::net;

    ChunkData cd;
    cd.chunk_x = 3;
    cd.chunk_z = -7;
    cd.full_chunk = true;
    cd.has_biomes = true;
    cd.blocks.assign(k_cd_blocks_size, 0);
    cd.data.assign(k_cd_nibbles_size, 0);
    for (int i = 0; i < k_cd_biomes_size; ++i) cd.biomes[i] = static_cast<std::uint8_t>(i);

    struct Cell { int lx, lz, y; std::uint8_t id, meta; };
    std::vector<Cell> cells;

    auto put_java = [&](int lx, int lz, int y, std::uint8_t java_id, std::uint8_t java_meta) {
        const RemappedBlockState m = remap_java18_block_state(java_id, java_meta);
        const int col = (lx << 4) | lz;
        cd.blocks[col * k_cd_column_blocks + y] = m.id;
        const int di = col * k_cd_column_nibbles + (y >> 1);
        if (y & 1)
            cd.data[di] = static_cast<std::uint8_t>((cd.data[di] & 0x0F) | (m.metadata << 4));
        else
            cd.data[di] = static_cast<std::uint8_t>((cd.data[di] & 0xF0) | m.metadata);
        cells.push_back({lx, lz, y, m.id, m.metadata});
    };

    put_java(1, 2, 0, 1, 0);       // stone, even-y low nibble, section 0
    put_java(15, 15, 15, 35, 5);   // wool meta 5, odd-y high nibble
    put_java(0, 0, 16, 2, 0);      // grass, section 1 boundary
    put_java(7, 9, 70, 125, 0);    // Java 125 <-> OCH 157 swap, section 4
    put_java(3, 4, 127, 3, 0);     // dirt at top, section 7, odd high nibble

    const std::uint16_t mask = compute_present_sections_128(cd.blocks.data());
    CHECK(mask == 0x93);  // sections 0,1,4,7

    const auto frame = encode_map_chunk_packet(cd, mask);
    CHECK(!frame.empty());

    // Strip VarInt length + packet id to reach the S21 payload.
    const FramePeekResult pk = peek_packet_frame(frame.data(), frame.size());
    CHECK(pk.complete && pk.error == WireError::ok);
    const std::uint8_t* body = frame.data() + pk.header_bytes;
    ByteReader idr(body, pk.body_bytes);
    const auto pid = idr.read_varint();
    CHECK(pid.ok() && pid.value == 0x21);
    const std::uint8_t* payload = body + idr.position();
    const std::size_t payload_len = pk.body_bytes - idr.position();

    ChunkData decoded;
    const ChunkDataError err = decode_map_chunk(payload, payload_len, decoded, true);
    CHECK(err == ChunkDataError::ok);
    CHECK(decoded.chunk_x == 3 && decoded.chunk_z == -7);
    CHECK(decoded.wire_mask == mask);

    for (const Cell& c : cells) {
        const int col = (c.lx << 4) | c.lz;
        const std::uint8_t got_id = decoded.blocks[col * k_cd_column_blocks + c.y];
        const int di = col * k_cd_column_nibbles + (c.y >> 1);
        const std::uint8_t got_meta = (c.y & 1)
            ? static_cast<std::uint8_t>((decoded.data[di] >> 4) & 0x0F)
            : static_cast<std::uint8_t>(decoded.data[di] & 0x0F);
        CHECK(got_id == c.id);
        CHECK(got_meta == (c.meta & 0x0F));
    }

    // Biome region round-trips as well.
    CHECK(decoded.has_biomes);
    CHECK(decoded.biomes[0] == 0 && decoded.biomes[127] == 127 && decoded.biomes[255] == 255);
}

int main() {
    test_varint_and_varlong();
    test_primitives_and_pos();
    test_block_remap();
    test_proto47_and_transport();
    test_session_login_keepalive_and_play_packets();
    test_session_fragmentation();
    test_session_compression();
    test_session_disconnect_and_oversized();
    test_chunk_decode();
    test_session_chunk_event();
    test_session_transaction_and_click_codec();
    test_client_settings_movement();
    test_block_interaction();
    test_player_name_normalization();
    test_chat_and_metadata_regressions();
    test_master_room_and_relay();
    test_master_directory_parse();
    test_server_session_login_status_play();
    test_chunk_encode_roundtrip();
    if (g_failed == 0) {
        std::printf("ALL NET UNIT TESTS PASSED\n");
        return 0;
    }
    std::printf("%d TEST(S) FAILED\n", g_failed);
    return 1;
}
