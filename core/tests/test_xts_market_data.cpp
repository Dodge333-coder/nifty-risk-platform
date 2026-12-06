// Tests for the offline Symphony XTS Market Data API binary-feed adapter
// (TPLAT-085; ADR-0004 Addendum 2, E1-A2 and E2-A2; Gate 0 rulings 1-5):
// raw DEFLATE inflation (known-answer vectors from Python zlib for stored,
// fixed, dynamic, empty, overlapping, and multi-block streams; every
// malformed-input refusal, each also refused by zlib; the output cap; and a
// deterministic mutation sweep that must never write past the buffer);
// binary64 and integer-with-divisor prices (exact ticks, half-away rounding,
// NaN, infinities, zero, negative, subnormal, and out-of-range values
// invalid); venue times (1980 epoch, venue clock offset); packet framing
// (plain and compressed headers, short headers, bad flags, overruns);
// message decoding in both encodings with exact lengths (the encoding is never
// inferred), header agreement, versions, depth counts, times, and inflate
// failures; sanitized real slices of capture 20261006_152537 (plain and
// compressed 1501 and 1502 packets, a multi-packet frame, 1105 and 1507
// status packets) whose values were cross-checked against the DhanHQ
// recording of the same seconds; the adapter (configuration checks,
// connection rules, change-only emission and the stale-packet guard, adapter
// feed sequences, venue sequence regressions, the market-data port rules,
// gaps and fresh data, latches, an end-to-end flow through an in-memory mock
// transport with a frame budget, digest determinism); the additive Socket.IO
// port change; the TPLAT-086 sink (applied events, unchanged and suppressed
// packets, gaps, and the first latch reported; refused and direct events not;
// digests unchanged with or without a sink); the UNCONFIRMED wire citations
// (well-formed, each decoder constant cited with its value); and source scans
// (no network, host names, endpoint paths, ambient time, I/O, threads,
// randomness, or assert; no string literal in the adapter sources; no link to
// another adapter).
// Self-contained and offline; no external test framework.
//
// Usage: xts_market_data_test <repository root>
// The repository root is used only to read the adapter sources. Time comes
// only from a ManualClock; no test opens a socket or resolves a name;
// synthetic keys are used everywhere except the real slices, which hold
// message codes, instrument identifiers, prices, sizes, and times only
// (Addendum 2 fixture rule). No value is a confirmed venue behaviour. The test
// writes no files. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

#include <trading_platform/adapters/raw_inflate.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_market_data_adapter.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/market_data/market_data_port.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace md = trading_platform::market_data;
namespace w = trading_platform::adapters::xts_md_wire;

namespace {

using E = ad::XtsMdError;
using O = ad::XtsMdFrameOutcome;
using F = ad::SocketIoFrameKind;
using IE = ad::InflateError;
using ENC = ad::XtsPriceEncoding;
using ME = md::MarketDataError;
using T = d::MarketEventType;
using Bytes = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::CONFIG_INSTRUMENTS_INVALID) == 0);
static_assert(static_cast<int>(E::CONFIG_CLOCK_OFFSET_INVALID) == 7);
static_assert(static_cast<int>(E::NOT_CONNECTED) == 8);
static_assert(static_cast<int>(E::HEARTBEAT_TIMEOUT) == 10);
static_assert(static_cast<int>(E::EVENT_UNKNOWN) == 13);
static_assert(static_cast<int>(E::LENGTH_MISMATCH) == 19);
static_assert(static_cast<int>(E::CODE_IGNORED) == 20);
static_assert(static_cast<int>(E::INSTRUMENT_UNMAPPED) == 25);
static_assert(static_cast<int>(E::XTS_SEQUENCE_REGRESSION) == 26);
static_assert(static_cast<int>(E::ADAPTER_FAILED) == 28);
static_assert(ad::xts_md_error_count == 29);
static_assert(static_cast<int>(O::APPLIED) == 0 && static_cast<int>(O::NO_EVENT) == 1 &&
              static_cast<int>(O::DROPPED) == 2 && static_cast<int>(O::GAP) == 3 &&
              static_cast<int>(O::ADAPTER_FAILED) == 4);
static_assert(static_cast<int>(ENC::BINARY64) == 0 && static_cast<int>(ENC::INT32_DIVISOR) == 1);
static_assert(static_cast<int>(IE::INPUT_TRUNCATED) == 0 &&
              static_cast<int>(IE::CODE_LENGTHS_INVALID) == 3 &&
              static_cast<int>(IE::OUTPUT_LIMIT) == 6 && static_cast<int>(IE::TRAILING_DATA) == 7);

template <typename Enum, typename Count> constexpr bool all_named(Count count)
{
    for (Count v = 0; v < count; ++v) {
        if (ad::to_string(static_cast<Enum>(v)) == "INVALID") {
            return false;
        }
    }
    return ad::to_string(static_cast<Enum>(count)) == "INVALID";
}
static_assert(all_named<E>(ad::xts_md_error_count));
static_assert(all_named<O>(ad::xts_md_frame_outcome_count));
static_assert(all_named<ENC>(ad::xts_price_encoding_count));
static_assert(all_named<IE>(ad::inflate_error_count));

// The adapter is a market-data port; every entry point is noexcept.
static_assert(std::is_base_of_v<md::MarketDataPort, ad::XtsMarketDataAdapter>);
static_assert(std::is_final_v<ad::XtsMarketDataAdapter>);
static_assert(!std::is_default_constructible_v<ad::XtsMarketDataAdapter>);
static_assert(noexcept(ad::XtsMarketDataAdapter::create(std::declval<ad::XtsMarketDataConfig>(),
                                                        std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<ad::XtsMarketDataAdapter&>().translate_frame(
    std::declval<const ad::SocketIoFrame&>())));
static_assert(noexcept(
    std::declval<ad::XtsMarketDataAdapter&>().pump(std::declval<ad::SocketIoTransportPort&>())));
static_assert(noexcept(std::declval<ad::XtsMarketDataAdapter&>().check_liveness()));
static_assert(noexcept(ad::next_packet(std::declval<std::span<const std::uint8_t>>())));
static_assert(noexcept(ad::decode_packet(std::declval<const ad::XtsMdFramedPacket&>(),
                                         ENC::BINARY64, 0,
                                         std::declval<std::span<std::uint8_t>>())));
static_assert(noexcept(ad::decode_price_binary64(std::uint64_t{0})));
static_assert(noexcept(ad::decode_price_int32(0, 0)));
static_assert(noexcept(ad::xts_md_venue_time(0, d::Duration{0})));
static_assert(noexcept(ad::raw_inflate(std::declval<std::span<const std::uint8_t>>(),
                                       std::declval<std::span<std::uint8_t>>())));

// The port change is additive (E2-A2): the attachments are the last member of
// an aggregate, so every existing three-member initializer still compiles and
// leaves them empty.
static_assert(std::is_aggregate_v<ad::SocketIoFrame>);
static_assert(std::is_same_v<decltype(ad::SocketIoFrame::attachments), std::vector<Bytes>>);

// The layouts are self-consistent.
static_assert(w::touchline_size_binary64 == 204 && w::market_depth_size_binary64 == 432 &&
              w::touchline_size_int32 == 160 && w::market_depth_size_int32 == 348);
static_assert(w::plain_header_size == 15 && w::compressed_header_size == 17);

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::string describe(const ad::XtsMdFrameReport& r)
{
    std::string out{ad::to_string(r.outcome)};
    if (r.fault) {
        out += " fault " + std::string{ad::to_string(*r.fault)};
    }
    if (r.error) {
        out += " error " + std::string{md::to_string(*r.error)};
    }
    out += " applied " + std::to_string(r.packets_applied) + " unchanged " +
           std::to_string(r.packets_unchanged) + " ignored " + std::to_string(r.packets_ignored) +
           " dropped " + std::to_string(r.packets_dropped) + " events " +
           std::to_string(r.events_applied) + "/" + std::to_string(r.events_dropped);
    return out;
}

void expect(const ad::XtsMdFrameReport& r, O outcome, std::optional<E> fault, std::string_view what)
{
    check(r.outcome == outcome && r.fault == fault,
          std::string{what} + ": want " + std::string{ad::to_string(outcome)} +
              (fault ? " " + std::string{ad::to_string(*fault)} : std::string{}) + ", got " +
              describe(r));
}

// Hex text to bytes (the fixtures below are hex).
Bytes from_hex(std::string_view text)
{
    const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    Bytes out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        out.push_back(static_cast<std::uint8_t>(nibble(text[i]) * 16 + nibble(text[i + 1])));
    }
    return out;
}

std::string to_hex(const d::Sha256Digest& digest)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : digest.bytes()) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 15]);
    }
    return out;
}

// SHA-256 of the real-slice flow in test_real_flow(), recomputed independently
// from the canonical encodings (TPLAT-085 handoff, scratchpad
// golden_digest.py): pins the event order, prices, sizes, times, and feed
// sequences of every emitted event and produced snapshot.
constexpr std::string_view golden_real_flow_digest =
    "38a572fda0666d79f51c7b5260cb9b0b7131acf221562934c969d6d4151722f1";

// ---------------------------------------------------------------------------
// Generated fixtures
// ---------------------------------------------------------------------------

struct RealPacket {
    std::string_view slice;
    int index;
    std::uint16_t code;
    std::int16_t segment;
    std::int32_t id;
    std::uint16_t uncompressed_size;
    std::size_t framed_size;
    bool decoded;
    std::uint64_t sequence;
    std::uint32_t exchange_time;
    std::int64_t bid_units;
    std::int64_t bid_size;
    std::int64_t ask_units;
    std::int64_t ask_size;
    std::int64_t last_units;
    std::int64_t last_quantity;
    std::int64_t volume;
    std::uint32_t trade_time;
    int compressed;
};

// BEGIN GENERATED FIXTURES (scratchpad gen_cpp.py; values cross-checked against DhanHQ)
// Inflate known-answer vectors (Python zlib, raw DEFLATE, wbits -15): stream, plain text.
constexpr std::string_view ka_stored_stream =
    "011c00e3ff73746f72656420626c6f636b2c206e6f20636f6d7072657373696f6e";
constexpr std::string_view ka_stored_plain =
    "73746f72656420626c6f636b2c206e6f20636f6d7072657373696f6e";
constexpr std::string_view ka_fixed_stream = "4b4c4a4ec44000";
constexpr std::string_view ka_fixed_plain = "616263616263616263616263616263616263616263";
constexpr std::string_view ka_dynamic_stream =
    "ddcd470e82501485617befbd7bed1d0145542c8bc081d3273cf388528218c2ee856d38fdce9f1cd1"
    "510da26b0edc6f2258fa57226f45c3c070340348934145e60b5b2063c3229eb2026024113090e4b9"
    "f20113d9eefc7c230b83adb815723bd04d607878382e128c646c5220fee595cf1f0886c291682c9e"
    "48a6d2996c2e5f2896ca956aadde68b6da9d2ef4fa83e1683c99cee68be58a5ad30cbbd9723b7e7f"
    "380aa7f3e5fa03";
constexpr std::string_view ka_dynamic_plain =
    "53796d70686f6e792058545320746f7563686c696e65203135303120616e64206d61726b65742064"
    "6570746820313530323b2065616368207061636b657420697320726177206465666c617465207769"
    "74682061203135206f722031372062797465206865616465722e2053796d70686f6e792058545320"
    "746f7563686c696e65203135303120616e64206d61726b657420646570746820313530323b206561"
    "6368207061636b657420697320726177206465666c61746520776974682061203135206f72203137"
    "2062797465206865616465722e2053796d70686f6e792058545320746f7563686c696e6520313530"
    "3120616e64206d61726b657420646570746820313530323b2065616368207061636b657420697320"
    "726177206465666c61746520776974682061203135206f722031372062797465206865616465722e"
    "20000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20212223242526"
    "2728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f";
constexpr std::string_view ka_empty_stream = "0300";
constexpr std::string_view ka_empty_plain = "";
constexpr std::string_view ka_run_stream = "4b4c1c05c40200";
constexpr std::string_view ka_run_plain =
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "61616161616161616161616161616161616161616161616161616161616161616161616161616161"
    "6161616161616161616161616161616161616161";
constexpr std::string_view ka_multi_stream =
    "4acb2c2a2e5148cac94fce564823820d000000ffff2b4e4dcecf4b5148cac94fce5628268e0300";
constexpr std::string_view ka_multi_plain =
    "666972737420626c6f636b20666972737420626c6f636b20666972737420626c6f636b2066697273"
    "7420626c6f636b207365636f6e6420626c6f636b207365636f6e6420626c6f636b207365636f6e64"
    "20626c6f636b207365636f6e6420626c6f636b20";
// Malformed streams (each rejected by Python zlib; reason in the test).
constexpr std::string_view bad_empty = "";
constexpr std::string_view bad_block_type_3 = "07";
constexpr std::string_view bad_stored_nlen = "01050000006162636465";
constexpr std::string_view bad_stored_truncated = "010500faff6162";
constexpr std::string_view bad_trailing =
    "011c00e3ff73746f72656420626c6f636b2c206e6f20636f6d7072657373696f6e00";
constexpr std::string_view bad_truncated_huffman =
    "ddcd470e82501485617befbd7bed1d0145542c8bc081d3273cf388528218c2ee856d38fdce9f1cd1"
    "510da26b0edc6f2258fa57226f45c3c070340348934145e60b5b2063c3229eb2026024113090e4b9"
    "f20113d9eefc7c230b83adb815723bd04d607878382e128c646c5220fee595cf1f0886c291682c9e"
    "48a6d2996c2e5f2896ca956aadde68b6da9d2ef4fa83e1683c99cee68be58a5ad30cbbd9723b7e7f"
    "380aa7f3e5";
constexpr std::string_view bad_distance_too_far = "030200";
constexpr std::string_view bad_symbol_286 = "ab1803";
constexpr std::string_view bad_distance_symbol_30 = "ab003e0000";
constexpr std::string_view bad_hlit_287 = "f500000000000000000000";
constexpr std::string_view bad_repeat_first = "0500820000000000";
constexpr std::string_view bad_oversubscribed = "0500920000000000";
constexpr std::string_view bad_no_end_of_block = "050090e07f1b00000000";
constexpr std::string_view bad_incomplete_literals = "05c081000000008020b6fda50e00000000";
// Sanitized real slices: attachment bytes only (Engine.IO prefix stripped), capture
// 20261006_152537. Codes, instrument identifiers, prices, sizes, and times only.
constexpr std::string_view slice_pair =
    "01dd050200ff9e000001000100cc007b00bbcbcac2800031ec7b6d0da6b283d94c0cffe7313098e7"
    "7e0b07f1567135814567cd04819df68adc209e58862158d4180c0edb1f6406f1607a606a0f434dff"
    "f57d0d23887e95fb02ccdf7b34370a44a781809a898319549fcf95801b2f7f461c002b3a10ec0036"
    "e7678803cc3c30ed19e50031f5c77f10c908840001de050200ff9e000001000100b001bc00bbc7ca"
    "c28000d1c5f93e0653d9c16c2686fff31818cc73bf858378ac40bc8aab092c336b2608ecb457e406"
    "f102de6a31224457da9f1063a00a00d928966108661b83c161fb83cc205e56aa36923b4eda278045"
    "f5f21591745fb09fc704a215fa8d904cb86c6f05f6ee5155b09319d2c0e09a3dc416ecfec3ee0658"
    "b8c0d41e86dafbebfb1ab0d1af725f80f97b8fe646c16d5233713083eaf3b91270e3e5cf88036045"
    "07821dc0e6fc0c71809907a63da31c20a6fef80f2219811000";
constexpr std::int64_t slice_pair_receive_ns = 1791280606055475700;
constexpr std::string_view slice_multi =
    "01dd050200e59e000001000100cc007a00bbcbcac280003a427b6d0da6b283d94c0c4fe7313038e7"
    "7e0b07f14e334154a481c0a17a072e30af09aa6fd64c207858ef005104d373f60c10283538384255"
    "bd15d002d3e1e9107e612537987e5825b2cebdb6d2c116aaefffaef634278e0007b0a44db903cc1c"
    "305d52e200b66d6531449ee1c77f10c908840001dd050200119f000001000100cc007a00bbcbcac2"
    "80002c1e7b6d0da6b283d94c0c82f319189c73bf858378777593c1a2b36682c04e7b250e10efd10a"
    "15b0a831181cb67fc204e2c1f4c0441da1a687a6db3282e884aced60bee2d6244510bd43aef575e0"
    "0e060798beb224f5b224f788036960c0e000d12dec00b3fbec191010818afff80f221981100001de"
    "050200e59e000001000100b001b800bbc7cac2800073230b7d0ca6b283d94c0c4fe7313038e77e0b"
    "07f15881f8341344551a081caa77e002f31ca17acf9e01823df50e8c28a260b003267a18597443bd"
    "03138a28d8dc7530b5201b9ba032b36602c14398fa2664f58fd06d340681c73051985a3078023301"
    "c5cd4f606ab1fb0fbb1b60e1023641a9c10166e25b012d301d9e0ee117567283e9875522ebdc6b2b"
    "1d6ca1fafeef6a4f73e20870004bda943bc0cc01d325250e60db561643e4197efc07918c40080001"
    "de050200119f000001000100b001bc00bbc7cac28000de11853e0653d9c16c2606c1f90c0cceb9df"
    "c2413c5620beab9b0c969935130476da2b7180781596b7904457dafb0a315005806c7cb44205cc36"
    "0683c3f64f9840bc05ac1a48369eb4376206f14a949590745fb09f0f567bcd5d17c984cbf613c16a"
    "8dfe8029863430b8669f08e661f71f7637c0c20526ea08b53734dd96114427646d07f315b7262982"
    "e81d72adaf03773038c0f49525a99725b9471c80b880c101a25bd80166f7d93320200215fff11f44"
    "32022100";
constexpr std::int64_t slice_multi_receive_ns = 1791280618436470800;
constexpr std::string_view slice_plain_touchline =
    "00dd0501009065000001000100cc00dd05040000000000000000000000673704d42f950700000000"
    "00010090650000f36cf6570000000000000000000000000000000000000000000000000000000000"
    "00000000000000000000000000000000000000f36cf65700000000cdcccccc6c2fd6400000000000"
    "000000000000000000000000000000000000000000000000000000cdcccccc6c2fd640f36cf65700"
    "0000000ad7a3703d0ae73f00000000d012d64066666666f632d640666666666608d64000000000f0"
    "06d640000000000000f8ff000000000100010000dd050200dd9e000001000100cc00dd0504000000"
    "0000000000000000b64fbd3d30950700000000000200dd9e0000f26cf65700000000410000000000"
    "00003333333333f785400100000000000401000000000000cdcccccccc088640010000000000f26c"
    "f657000000000000000000e0854041000000000000007124060000000000824100000000000029bd"
    "00000000000052b81e85ebcf8340e06cf65700000000013738dd851d43400000000000608040cdcc"
    "cccccce0854000000000006080406666666666a67f40000000000000f8ff000000000100010000dd"
    "050200de9e000001000100cc00dd05040000000000000000000000694fbd3d309507000000000002"
    "00de9e0000f36cf65700000000c2d70100000000009a9999999999a93f2600000000003773050000"
    "0000009a9999999999b93f8c0000000000f36cf657000000009a9999999999b93fcb020000000000"
    "00c2d70100000000007fc114000000000084e3e30400000000cdccccccccccf03ff36cf657000000"
    "004d9d5f7bc86558c0333333333333fb3f333333333333fb3f9a9999999999a93f9a999999999910"
    "40000000000000f8ff0000000001000100";
constexpr std::int64_t slice_plain_touchline_receive_ns = 1791280539188930400;
constexpr std::string_view slice_plain_depth =
    "00de050200dd9e000001000100b001de05040000000000000000000000de61654c30950700000000"
    "000200dd9e0000f26cf657000000000500000041000000000000003333333333f785400100000000"
    "008200000000000000cdccccccccf68540020000000000c3000000000000006666666666f6854002"
    "000000000041000000000000000000000000f6854001000000000041000000000000006666666666"
    "f48540010000000000050000000401000000000000cdcccccccc0886400100000000004100000000"
    "00000000000000002086400100000000008200000000000000666666666620864001000000000041"
    "00000000000000333333333323864001000000000041000000000000009a99999999238640010000"
    "00000041000000000000003333333333f785400100000000000401000000000000cdcccccccc0886"
    "40010000000000f26cf657000000000000000000e085404100000000000000712406000000000082"
    "4100000000000029bd00000000000052b81e85ebcf8340e06cf65700000000013738dd851d434000"
    "00000000608040cdcccccccce0854000000000006080406666666666a67f40000000000000f8ff00"
    "00000001000100";
constexpr std::int64_t slice_plain_depth_receive_ns = 1791280539190173700;
constexpr std::string_view slice_status_1105 =
    "015104020076fb000001000100b00072000b6461614000b3ea893e0653d9c16c2686b2df0c0cbc79"
    "dfc2413c6e20966160643233cd65606437323635000221064611437d20b4b430503034b232300022"
    "05475f0e06462e4313732343334b3303032e08cfd2d2d0d0c4c0800f458e9f8191d1401044888208"
    "311021c1c028c9800b0000";
constexpr std::int64_t slice_status_1105_receive_ns = 1791280820330899100;
constexpr std::string_view slice_status_1507 =
    "01e30501000000000000000000660052007bcccac280004b5b0e5dd79fca0e663382c963b9dfc2a1"
    "3c05460646b3908c5405e79cfce2ccbc7485c4d2e492ccfc3c85e2d4e262109d9158ac909a97929a"
    "a290965fa46060a6e0ef1ca260646064a60700";
constexpr std::int64_t slice_status_1507_receive_ns = 1791280749114923100;
// One row per packet: slice, index, code, segment, identifier, uncompressed size, framed
// size, decoded, venue sequence, exchange time, bid units, bid size, ask units, ask size,
// last price units, last quantity, cumulative volume, last trade time, compressed.
const RealPacket real_packets[] = {
    {"pair", 0, 1501, 2, 40703, 204, 140, true, 2134359263741788u, 1475767607u, 1000, 8522410, 1500,
     3237910, 1000, 195, 1517143485, 1475767606u, 1},
    {"pair", 1, 1502, 2, 40703, 432, 205, true, 2134359510315867u, 1475767607u, 1000, 8522410, 1500,
     3237910, 1000, 195, 1517143485, 1475767606u, 1},
    {"multi", 0, 1501, 2, 40677, 204, 139, true, 2134359263744556u, 1475767619u, 5081500, 715,
     5101000, 130, 5163500, 65, 751985, 1475767613u, 1},
    {"multi", 1, 1501, 2, 40721, 204, 139, true, 2134359263758340u, 1475767619u, 1000, 6499805,
     1500, 2402530, 1500, 65, 560117025, 1475767619u, 1},
    {"multi", 2, 1502, 2, 40677, 432, 201, true, 2134359510440349u, 1475767619u, 5081500, 715,
     5101000, 130, 5163500, 65, 751985, 1475767613u, 1},
    {"multi", 3, 1502, 2, 40721, 432, 205, true, 2134359510440011u, 1475767619u, 1000, 6499805,
     1500, 2402530, 1500, 65, 560117025, 1475767619u, 1},
    {"plain_touchline", 0, 1501, 1, 26000, 204, 219, true, 2134357490022247u, 1475767539u, 0, 0, 0,
     0, 227177000, 0, 0, 1475767539u, 0},
    {"plain_touchline", 1, 1501, 2, 40669, 204, 219, true, 2134359263760310u, 1475767538u, 7029000,
     65, 7051000, 260, 7000000, 65, 48425, 1475767520u, 0},
    {"plain_touchline", 2, 1501, 2, 40670, 204, 219, true, 2134359263760233u, 1475767539u, 500,
     120770, 1000, 357175, 1000, 715, 82043780, 1475767539u, 0},
    {"plain_depth", 0, 1502, 2, 40669, 432, 447, true, 2134359509656030u, 1475767538u, 7029000, 65,
     7051000, 260, 7000000, 65, 48425, 1475767520u, 0},
    {"status_1105", 0, 1105, 2, 64374, 176, 131, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
    {"status_1507", 0, 1507, 1, 0, 102, 99, false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1},
};
// Depth levels of slice_plain_depth (units, size), levels one to five.
const std::pair<std::int64_t, std::int64_t> real_depth_bids[] = {
    {7029000, 65}, {7028500, 130}, {7028000, 195}, {7027500, 65}, {7025500, 65}};
const std::pair<std::int64_t, std::int64_t> real_depth_asks[] = {
    {7051000, 260}, {7080000, 65}, {7080500, 130}, {7084000, 65}, {7084500, 65}};
// END GENERATED FIXTURES

struct Slice {
    std::string_view name;
    std::string_view bytes;
    std::int64_t receive_ns;
};

const Slice slices[] = {
    {"plain_touchline", slice_plain_touchline, slice_plain_touchline_receive_ns},
    {"plain_depth", slice_plain_depth, slice_plain_depth_receive_ns},
    {"pair", slice_pair, slice_pair_receive_ns},
    {"multi", slice_multi, slice_multi_receive_ns},
    {"status_1507", slice_status_1507, slice_status_1507_receive_ns},
    {"status_1105", slice_status_1105, slice_status_1105_receive_ns},
};

// ---------------------------------------------------------------------------
// Synthetic messages (both encodings)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'791'280'000'000'000'000;
constexpr std::int64_t second_ns = 1'000'000'000;
constexpr std::int64_t staleness_ns = 2'000'000'000;
constexpr std::int64_t heartbeat_ns = 5'000'000'000;
constexpr std::int64_t ist_offset_ns = 19'800LL * second_ns;
constexpr std::uint64_t producer = 9;
constexpr std::uint64_t first_contract = 700;
constexpr std::uint64_t first_sequence = 300;
constexpr std::int32_t divisor_fo = 100;
constexpr std::uint32_t ets0 = 1'475'767'000;

// Synthetic venue keys (derivatives segment) and the instruments they map to.
constexpr std::int16_t seg_fo = 2;
constexpr std::int32_t id_a = 1001;
constexpr std::uint64_t inst_a = 11;
constexpr std::int32_t id_b = 2002;
constexpr std::uint64_t inst_b = 22;
constexpr std::int32_t id_c = 3003;  // Mapped, never subscribed.
constexpr std::uint64_t inst_c = 33;

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

// One depth row: price in domain units (0.0001) and size.
struct Row {
    std::int64_t units;
    std::int64_t size;
};

// A 1501 or 1502 message. Prices are written from domain units in the chosen
// encoding unless a raw wire value overrides the level-one bid price.
struct Msg {
    std::uint16_t code = w::code_touchline;
    std::int16_t segment = seg_fo;
    std::int32_t id = id_a;
    std::uint16_t version = 4;
    std::uint64_t sequence = 100;
    std::uint64_t exchange_time = ets0;
    std::array<Row, 5> bids{
        {{1'000'000, 50}, {999'500, 75}, {999'000, 100}, {998'500, 125}, {998'000, 150}}};
    std::array<Row, 5> asks{
        {{1'000'500, 60}, {1'001'000, 80}, {1'001'500, 90}, {1'002'000, 110}, {1'002'500, 130}}};
    std::int32_t bid_count = 5;
    std::int32_t ask_count = 5;
    std::int64_t last_units = 1'000'200;
    std::int64_t last_quantity = 25;
    std::int64_t volume = 5'000;
    std::int64_t trade_time = ets0 - 2;
    std::optional<std::uint64_t> raw_bid_price;
};

class Writer {
  public:
    Writer& u8(std::uint8_t v)
    {
        bytes.push_back(v);
        return *this;
    }
    Writer& u16(std::uint16_t v) { return le(v, 2); }
    Writer& i16(std::int16_t v) { return le(static_cast<std::uint16_t>(v), 2); }
    Writer& u32(std::uint32_t v) { return le(v, 4); }
    Writer& i32(std::int32_t v) { return le(static_cast<std::uint32_t>(v), 4); }
    Writer& u64(std::uint64_t v) { return le(v, 8); }
    Writer& i64(std::int64_t v) { return le(static_cast<std::uint64_t>(v), 8); }
    Writer& raw(const Bytes& b)
    {
        bytes.insert(bytes.end(), b.begin(), b.end());
        return *this;
    }

    Bytes bytes;

  private:
    Writer& le(std::uint64_t v, int n)
    {
        for (int i = 0; i < n; ++i) {
            bytes.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
        return *this;
    }
};

std::uint64_t b64(double v) { return std::bit_cast<std::uint64_t>(v); }

void put_price(Writer& out, std::int64_t units, ENC encoding, std::optional<std::uint64_t> raw = {})
{
    if (encoding == ENC::BINARY64) {
        out.u64(raw ? *raw : b64(static_cast<double>(units) / 10'000.0));
    } else {
        out.i32(raw ? static_cast<std::int32_t>(*raw)
                    : static_cast<std::int32_t>(units * divisor_fo / 10'000));
    }
}

Bytes message(const Msg& m, ENC encoding)
{
    Writer out;
    out.u16(m.code).u16(m.version).u16(0).u64(0).u64(m.sequence).i32(0);
    out.i16(m.segment).i32(m.id).u64(m.exchange_time);
    const auto row = [&](const Row& r, std::optional<std::uint64_t> raw = {}) {
        out.i64(r.size);
        put_price(out, r.units, encoding, raw);
        out.u32(1).i16(0);
    };
    if (m.code == w::code_market_depth) {
        out.i32(m.bid_count);
        for (std::size_t i = 0; i < 5; ++i) {
            row(m.bids[i], i == 0 ? m.raw_bid_price : std::nullopt);
        }
        out.i32(m.ask_count);
        for (const Row& r : m.asks) {
            row(r);
        }
    }
    row(m.bids[0], m.raw_bid_price);
    row(m.asks[0]);
    out.u64(m.exchange_time);
    put_price(out, m.last_units, encoding);
    out.i64(m.last_quantity).i64(0).i64(0).i64(m.volume);
    put_price(out, m.last_units, encoding);  // Average price (not read).
    out.i64(m.trade_time);
    for (int i = 0; i < (encoding == ENC::BINARY64 ? 6 : 5); ++i) {
        put_price(out, m.last_units, encoding);  // Session statistics (not read).
    }
    out.i16(0).i16(0).i16(1).i16(1);
    return std::move(out.bytes);
}

// A packet header around a payload. `uncompressed` is the size field.
Bytes packet(const Bytes& payload, bool compressed, std::uint16_t code, std::int16_t segment,
             std::int32_t id, std::uint16_t uncompressed)
{
    Writer out;
    out.u8(compressed ? 1 : 0).u16(code).i16(segment).i32(id).i16(1).i16(1).u16(uncompressed);
    if (compressed) {
        out.u16(static_cast<std::uint16_t>(payload.size()));
    }
    out.raw(payload);
    return std::move(out.bytes);
}

// One stored (uncompressed) raw DEFLATE block holding `data`.
Bytes stored_deflate(const Bytes& data)
{
    Writer out;
    const auto len = static_cast<std::uint16_t>(data.size());
    out.u8(0x01).u16(len).u16(static_cast<std::uint16_t>(~len)).raw(data);
    return std::move(out.bytes);
}

Bytes plain_packet(const Msg& m, ENC encoding = ENC::BINARY64)
{
    const Bytes msg = message(m, encoding);
    return packet(msg, false, m.code, m.segment, m.id, static_cast<std::uint16_t>(msg.size()));
}

Bytes compressed_packet(const Msg& m, ENC encoding = ENC::BINARY64)
{
    const Bytes msg = message(m, encoding);
    return packet(stored_deflate(msg), true, m.code, m.segment, m.id,
                  static_cast<std::uint16_t>(msg.size()));
}

Bytes join(std::initializer_list<Bytes> parts)
{
    Bytes out;
    for (const Bytes& p : parts) {
        out.insert(out.end(), p.begin(), p.end());
    }
    return out;
}

ad::XtsMdResult<ad::XtsMdPacket> decode(const Bytes& bytes, ENC encoding = ENC::BINARY64,
                                        std::int32_t divisor = divisor_fo)
{
    const auto framed = ad::next_packet(bytes);
    if (!framed.has_value()) {
        return framed.error();
    }
    std::array<std::uint8_t, 512> scratch{};
    return ad::decode_packet(framed.value(), encoding, divisor, scratch);
}

std::optional<E> decode_error(const Bytes& bytes, ENC encoding = ENC::BINARY64,
                              std::int32_t divisor = divisor_fo)
{
    const auto r = decode(bytes, encoding, divisor);
    return r.has_value() ? std::nullopt : std::optional<E>{r.error()};
}

// ---------------------------------------------------------------------------
// Adapter fixtures
// ---------------------------------------------------------------------------

constexpr std::string_view binary_event = "md-binary";
constexpr std::string_view status_event = "md-status";

ad::XtsMarketDataConfig make_config(ENC encoding = ENC::BINARY64)
{
    return ad::XtsMarketDataConfig{{{seg_fo, id_a, d::InstrumentId{inst_a}},
                                    {seg_fo, id_b, d::InstrumentId{inst_b}},
                                    {seg_fo, id_c, d::InstrumentId{inst_c}}},
                                   {std::string{binary_event}, std::string{status_event}},
                                   encoding,
                                   encoding == ENC::INT32_DIVISOR
                                       ? std::vector<ad::XtsMdPriceDivisor>{{seg_fo, divisor_fo}}
                                       : std::vector<ad::XtsMdPriceDivisor>{},
                                   d::Duration{ist_offset_ns},
                                   d::ProducerId{producer},
                                   d::ContractId{first_contract},
                                   d::SequenceNumber{first_sequence},
                                   d::Duration{staleness_ns},
                                   d::Duration{heartbeat_ns},
                                   64};
}

ad::XtsMarketDataAdapter make_adapter(const d::Clock& clock, ad::XtsMarketDataConfig config)
{
    auto created = ad::XtsMarketDataAdapter::create(std::move(config), clock);
    if (!created.has_value()) {
        std::fprintf(stderr, "FATAL: fixture adapter refused: %.*s\n",
                     static_cast<int>(ad::to_string(created.error()).size()),
                     ad::to_string(created.error()).data());
        std::abort();
    }
    return std::move(created.value());
}

ad::SocketIoFrame frame(F kind) { return ad::SocketIoFrame{kind, {}, {}, {}}; }

ad::SocketIoFrame event(std::string_view name, std::vector<Bytes> attachments)
{
    // The text payload is the Socket.IO placeholder; the adapter ignores it.
    return ad::SocketIoFrame{F::EVENT, std::string{name}, "{\"_placeholder\":true,\"num\":0}",
                             std::move(attachments)};
}

// A clock, an adapter, and helpers. Not movable (the adapter keeps a pointer
// to the clock).
struct Rig {
    explicit Rig(ad::XtsMarketDataConfig config = make_config())
        : clock{t_at(0)}, a{make_adapter(clock, std::move(config))}
    {
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void at(std::int64_t offset) { clock.set_time(t_at(offset)); }
    ad::XtsMdFrameReport connect() { return a.translate_frame(frame(F::CONNECTED)); }
    ad::XtsMdFrameReport send(const Bytes& attachment, std::string_view name = binary_event)
    {
        return a.translate_frame(event(name, {attachment}));
    }
    // Subscribes a and b and connects.
    void open()
    {
        check(!a.subscribe(d::InstrumentId{inst_a}) && !a.subscribe(d::InstrumentId{inst_b}),
              "rig: subscribe");
        expect(connect(), O::NO_EVENT, std::nullopt, "rig: connect");
    }
    md::MarketStateResult snap(std::uint64_t instrument = inst_a)
    {
        return a.snapshot(d::InstrumentId{instrument});
    }

    d::ManualClock clock;
    ad::XtsMarketDataAdapter a;
};

d::MarketValidity validity(const md::MarketStateResult& r)
{
    return r.has_value() ? r.value().validity() : d::MarketValidity{false, false, false};
}

std::int64_t last_units(const md::MarketStateResult& r)
{
    return r.has_value() && r.value().last_valid_price() ? r.value().last_valid_price()->units()
                                                         : -1;
}

// In-memory mock transport (no socket): hands out queued frames.
class MockTransport final : public ad::SocketIoTransportPort {
  public:
    ad::SocketIoOpenStatus open(const ad::SocketIoSubscription&) noexcept override
    {
        return ad::SocketIoOpenStatus::STARTED;
    }
    std::optional<ad::SocketIoFrame> poll() noexcept override
    {
        if (frames.empty()) {
            return std::nullopt;
        }
        ad::SocketIoFrame f = std::move(frames.front());
        frames.pop_front();
        return f;
    }
    void close() noexcept override {}

    std::deque<ad::SocketIoFrame> frames;
};

// ---------------------------------------------------------------------------
// Inflate
// ---------------------------------------------------------------------------

std::optional<IE> inflate_error(std::string_view stream, std::size_t cap = 1024)
{
    const Bytes in = from_hex(stream);
    Bytes out(cap);
    return ad::raw_inflate(in, out).error;
}

void test_inflate()
{
    struct Known {
        std::string_view name;
        std::string_view stream;
        std::string_view plain;
    };
    const Known known[] = {
        {"stored", ka_stored_stream, ka_stored_plain},
        {"fixed", ka_fixed_stream, ka_fixed_plain},
        {"dynamic", ka_dynamic_stream, ka_dynamic_plain},
        {"empty", ka_empty_stream, ka_empty_plain},
        {"overlapping run", ka_run_stream, ka_run_plain},
        {"multi-block", ka_multi_stream, ka_multi_plain},
        // Fixed, then a stored block whose padding bits are ones (they must be
        // discarded), then a final fixed block: "abcd" (accepted by zlib).
        {"stored block after nonzero padding", "4a04e00200fdff62634b0100", "61626364"},
    };
    for (const Known& k : known) {
        const Bytes in = from_hex(k.stream);
        const Bytes want = from_hex(k.plain);
        const std::string name{k.name};
        Bytes exact(want.size());
        const auto r = ad::raw_inflate(in, exact);
        check(!r.error && r.size == want.size() && exact == want, "inflate: " + name + " exact");
        Bytes roomy(want.size() + 16);
        const auto r2 = ad::raw_inflate(in, roomy);
        check(!r2.error && r2.size == want.size() &&
                  std::equal(want.begin(), want.end(), roomy.begin()),
              "inflate: " + name + " in a larger buffer");
        if (!want.empty()) {
            Bytes small(want.size() - 1);
            check(ad::raw_inflate(in, small).error == IE::OUTPUT_LIMIT,
                  "inflate: " + name + " one byte short is OUTPUT_LIMIT");
        }
    }
    // The vectors exercise each block type (BTYPE is bits 1-2 of byte 0).
    check(((from_hex(ka_stored_stream)[0] >> 1) & 3) == 0 &&
              ((from_hex(ka_fixed_stream)[0] >> 1) & 3) == 1 &&
              ((from_hex(ka_dynamic_stream)[0] >> 1) & 3) == 2,
          "inflate: vectors cover stored, fixed, and dynamic blocks");
    {
        const Bytes in = from_hex(ka_empty_stream);
        check(ad::raw_inflate(in, std::span<std::uint8_t>{}) == ad::InflateResult{0, std::nullopt},
              "inflate: empty stream into an empty buffer");
        const Bytes fixed = from_hex(ka_fixed_stream);
        check(ad::raw_inflate(fixed, std::span<std::uint8_t>{}).error == IE::OUTPUT_LIMIT,
              "inflate: any output into an empty buffer is OUTPUT_LIMIT");
    }

    struct Bad {
        std::string_view name;
        std::string_view stream;
        IE error;
    };
    const Bad bad[] = {
        {"empty input", bad_empty, IE::INPUT_TRUNCATED},
        {"block type 3", bad_block_type_3, IE::BLOCK_TYPE_INVALID},
        {"stored length and complement disagree", bad_stored_nlen, IE::STORED_LENGTH_INVALID},
        {"stored block cut short", bad_stored_truncated, IE::INPUT_TRUNCATED},
        {"byte after the final block", bad_trailing, IE::TRAILING_DATA},
        {"Huffman data cut short", bad_truncated_huffman, IE::INPUT_TRUNCATED},
        {"distance before the output", bad_distance_too_far, IE::DISTANCE_TOO_FAR},
        {"length symbol 286", bad_symbol_286, IE::SYMBOL_INVALID},
        {"distance symbol 30", bad_distance_symbol_30, IE::SYMBOL_INVALID},
        {"287 literal/length codes", bad_hlit_287, IE::CODE_LENGTHS_INVALID},
        {"repeat with nothing to repeat", bad_repeat_first, IE::CODE_LENGTHS_INVALID},
        {"over-subscribed code-length code", bad_oversubscribed, IE::CODE_LENGTHS_INVALID},
        {"no end-of-block code", bad_no_end_of_block, IE::CODE_LENGTHS_INVALID},
        {"incomplete literal/length code", bad_incomplete_literals, IE::CODE_LENGTHS_INVALID},
        // Added after the mutation sweep (scratchpad gen_vectors2.py; each refused
        // by Python zlib): a repeat one length past the end; an incomplete
        // code-length code (the stream ends right after it, so only the check on
        // the code itself can refuse it); an incomplete distance code.
        {"repeat one past the last length", "050090e0bf1b00000000", IE::CODE_LENGTHS_INVALID},
        {"repeat one past the last length (otherwise valid)", "05c1a1000000000020d6fc251a02",
         IE::CODE_LENGTHS_INVALID},
        {"incomplete code-length code", "05008000", IE::CODE_LENGTHS_INVALID},
        {"incomplete distance code", "05c181000000008020d6fc257a01", IE::CODE_LENGTHS_INVALID},
    };
    for (const Bad& b : bad) {
        const auto got = inflate_error(b.stream);
        check(got == b.error, "inflate: " + std::string{b.name} + " is " +
                                  std::string{ad::to_string(b.error)} + ", got " +
                                  (got ? std::string{ad::to_string(*got)} : std::string{"ok"}));
    }

    // Deterministic mutation sweep: flipped bits, truncations, and inserted
    // bytes over every valid stream and every real compressed payload. The
    // inflater must return (a value or a refusal) and never report more output
    // than the buffer holds; the same input gives the same result.
    std::vector<Bytes> seeds;
    for (const Known& k : known) {
        seeds.push_back(from_hex(k.stream));
    }
    for (const Slice& s : slices) {
        const Bytes all = from_hex(s.bytes);
        std::span<const std::uint8_t> rest{all};
        while (!rest.empty()) {
            const auto p = ad::next_packet(rest);
            if (!p.has_value()) {
                break;
            }
            if (p.value().deflated) {
                seeds.emplace_back(p.value().payload.begin(), p.value().payload.end());
            }
            rest = rest.subspan(p.value().size);
        }
    }
    check(seeds.size() >= 14u, "inflate: mutation seeds include real payloads");
    std::uint64_t state = 0x9E37'79B9'7F4A'7C15u;
    const auto next = [&state] {
        state = state * 6'364'136'223'846'793'005u + 1'442'695'040'888'963'407u;
        return static_cast<std::size_t>(state >> 33);
    };
    std::size_t runs = 0;
    std::size_t refused = 0;
    bool bounded = true;
    bool repeatable = true;
    for (const Bytes& seed : seeds) {
        for (int i = 0; i < 400; ++i) {
            Bytes in = seed;
            switch (next() % 3) {
            case 0:
                if (!in.empty()) {
                    in[next() % in.size()] ^= static_cast<std::uint8_t>(1u << (next() % 8));
                }
                break;
            case 1:
                in.resize(in.empty() ? 0 : next() % in.size());
                break;
            default:
                in.insert(in.begin() + static_cast<std::ptrdiff_t>(next() % (in.size() + 1)),
                          static_cast<std::uint8_t>(next()));
                break;
            }
            Bytes out(512);
            const auto r = ad::raw_inflate(in, out);
            Bytes again(512);
            const auto r2 = ad::raw_inflate(in, again);
            bounded = bounded && r.size <= out.size();
            repeatable = repeatable && r == r2 && out == again;
            refused += r.error ? 1u : 0u;
            ++runs;
        }
    }
    check(bounded, "inflate: mutation sweep never exceeds the buffer");
    check(repeatable, "inflate: mutation sweep is deterministic");
    check(runs == seeds.size() * 400u && refused > runs / 4,
          "inflate: mutation sweep ran (" + std::to_string(runs) + " runs, " +
              std::to_string(refused) + " refused)");
}

// ---------------------------------------------------------------------------
// Prices and times
// ---------------------------------------------------------------------------

void test_prices()
{
    const auto units = [](ad::XtsMdPrice p) { return p ? p->units() : -1; };
    check(units(ad::decode_price_binary64(b64(0.05))) == 500, "price: 0.05");
    check(units(ad::decode_price_binary64(b64(516.35))) == 5'163'500, "price: 516.35");
    check(units(ad::decode_price_binary64(b64(22717.7))) == 227'177'000, "price: 22717.7");
    check(units(ad::decode_price_binary64(b64(0.00005000001))) == 1,
          "price: half a unit rounds up");
    // 0.00025 * 10000 is exactly 2.5 in binary64: half away from zero gives 3.
    check(0.00025 * 10'000.0 == 2.5 && units(ad::decode_price_binary64(b64(0.00025))) == 3,
          "price: an exact half rounds away from zero");
    check(!ad::decode_price_binary64(b64(0.00004999)), "price: below half a unit is invalid");
    check(!ad::decode_price_binary64(b64(std::numeric_limits<double>::quiet_NaN())),
          "price: NaN is invalid");
    check(!ad::decode_price_binary64(b64(std::numeric_limits<double>::infinity())) &&
              !ad::decode_price_binary64(b64(-std::numeric_limits<double>::infinity())),
          "price: infinities are invalid");
    check(!ad::decode_price_binary64(b64(0.0)) && !ad::decode_price_binary64(b64(-0.0)) &&
              !ad::decode_price_binary64(b64(-1.5)),
          "price: zero, negative zero, and negative are invalid");
    check(!ad::decode_price_binary64(b64(std::numeric_limits<double>::denorm_min())),
          "price: subnormal is invalid");
    check(!ad::decode_price_binary64(b64(1e300)) && !ad::decode_price_binary64(b64(9.3e14)),
          "price: out of range is invalid");
    bool ticks = true;
    for (int k = 1; k <= 20'000; ++k) {  // Every 0.05 tick up to 1000.
        ticks = ticks && units(ad::decode_price_binary64(b64(k / 20.0))) == k * 500;
    }
    check(ticks, "price: every 0.05 tick up to 1000 is exact");

    check(units(ad::decode_price_int32(12'345, 100)) == 1'234'500, "price: 12345 / 100");
    check(units(ad::decode_price_int32(834'567, 10'000'000)) == 835,
          "price: 834567 / 10^7 rounds to 835 units");
    check(units(ad::decode_price_int32(1'500, 10'000'000)) == 2 &&
              units(ad::decode_price_int32(1'499, 10'000'000)) == 1,
          "price: half away from zero");
    check(units(ad::decode_price_int32(std::numeric_limits<std::int32_t>::max(), 1)) ==
              std::int64_t{std::numeric_limits<std::int32_t>::max()} * 10'000,
          "price: the largest raw value");
    check(!ad::decode_price_int32(1, 10'000'000) && !ad::decode_price_int32(0, 100) &&
              !ad::decode_price_int32(-5, 100),
          "price: below half a unit, zero, and negative are invalid");
    check(!ad::decode_price_int32(5, 0) && !ad::decode_price_int32(5, -100),
          "price: a divisor that is not positive is invalid");

    const auto t = [](std::uint32_t s, std::int64_t offset) {
        const auto v = ad::xts_md_venue_time(s, d::Duration{offset});
        return v ? v->nanoseconds_since_epoch() : -1;
    };
    check(t(0, 0) == 315'532'800LL * second_ns, "time: 1980-01-01 is Unix 315532800");
    check(t(1'475'767'607u, ist_offset_ns) == 1'791'280'607LL * second_ns,
          "time: venue seconds minus the IST offset");
    check(t(std::numeric_limits<std::uint32_t>::max(), -14LL * 3600 * second_ns) > 0,
          "time: the largest value with the largest negative offset");
    check(!ad::xts_md_venue_time(0, d::Duration{std::numeric_limits<std::int64_t>::min()}),
          "time: an offset that cannot be negated is refused");
}

// ---------------------------------------------------------------------------
// Framing and decoding (synthetic)
// ---------------------------------------------------------------------------

void test_framing()
{
    const Bytes plain = plain_packet(Msg{});
    const Bytes packed = compressed_packet(Msg{});
    {
        const auto p = ad::next_packet(plain);
        check(p.has_value() && !p.value().deflated && p.value().code == w::code_touchline &&
                  p.value().exchange_segment == seg_fo && p.value().instrument_id == id_a &&
                  p.value().uncompressed_size == 204 && p.value().payload.size() == 204 &&
                  p.value().size == 15u + 204u,
              "framing: plain packet header");
    }
    {
        const auto p = ad::next_packet(packed);
        check(p.has_value() && p.value().deflated && p.value().uncompressed_size == 204 &&
                  p.value().payload.size() == 204u + 5u && p.value().size == 17u + 209u,
              "framing: compressed packet header");
    }
    {
        const Bytes two = join({plain, packed});
        const auto p = ad::next_packet(two);
        check(p.has_value() && p.value().size == plain.size(),
              "framing: the first of two packets stops at its own end");
    }
    const auto err = [](const Bytes& b) {
        const auto p = ad::next_packet(b);
        return p.has_value() ? std::nullopt : std::optional<E>{p.error()};
    };
    check(err(Bytes(plain.begin(), plain.begin() + 14)) == E::PACKET_TOO_SHORT,
          "framing: 14 bytes is PACKET_TOO_SHORT");
    check(err(Bytes(packed.begin(), packed.begin() + 16)) == E::PACKET_TOO_SHORT,
          "framing: a compressed header needs 17 bytes");
    Bytes flag = plain;
    flag[0] = 2;
    check(err(flag) == E::COMPRESSION_FLAG_INVALID, "framing: flag 2 is refused");
    check(err(Bytes(plain.begin(), plain.end() - 1)) == E::PACKET_OVERRUN,
          "framing: a plain payload past the end is PACKET_OVERRUN");
    check(err(Bytes(packed.begin(), packed.end() - 1)) == E::PACKET_OVERRUN,
          "framing: a compressed payload past the end is PACKET_OVERRUN");
    const Bytes empty_payload = packet({}, false, 1105, seg_fo, id_a, 0);
    const auto e = ad::next_packet(empty_payload);
    check(e.has_value() && e.value().size == 15u && e.value().payload.empty(),
          "framing: an empty payload frames");
}

void check_decoded(const ad::XtsMdPacket& p, const Msg& m, std::string_view what)
{
    const std::string name{what};
    check(p.code == m.code && p.exchange_segment == m.segment && p.instrument_id == m.id &&
              p.xts_sequence == m.sequence && p.exchange_time_seconds == m.exchange_time,
          name + ": header fields");
    const std::size_t levels = m.code == w::code_touchline ? 1u : 5u;
    check(p.levels == levels, name + ": levels");
    bool rows = true;
    for (std::size_t i = 0; i < levels; ++i) {
        rows = rows && p.bids[i].price && p.bids[i].price->units() == m.bids[i].units &&
               p.bids[i].size.value() == m.bids[i].size && p.asks[i].price &&
               p.asks[i].price->units() == m.asks[i].units &&
               p.asks[i].size.value() == m.asks[i].size;
    }
    for (std::size_t i = levels; i < 5; ++i) {
        rows = rows && !p.bids[i].price && p.bids[i].size.value() == 0 && !p.asks[i].price;
    }
    check(rows, name + ": depth rows");
    check(p.last_price && p.last_price->units() == m.last_units &&
              p.last_quantity.value() == m.last_quantity &&
              p.cumulative_volume.value() == m.volume &&
              p.last_trade_time_seconds == static_cast<std::uint32_t>(m.trade_time),
          name + ": trade fields");
}

void test_decode()
{
    for (const ENC enc : {ENC::BINARY64, ENC::INT32_DIVISOR}) {
        const std::string e{ad::to_string(enc)};
        Msg depth;
        depth.code = w::code_market_depth;
        depth.sequence = 77;
        for (const Msg& m : {Msg{}, depth}) {
            const std::string what = "decode " + e + " " + std::to_string(m.code);
            for (const bool compressed : {false, true}) {
                const Bytes b = compressed ? compressed_packet(m, enc) : plain_packet(m, enc);
                const auto r = decode(b, enc);
                check(r.has_value(), what + (compressed ? " compressed" : " plain") + " decodes");
                if (r.has_value()) {
                    check_decoded(r.value(), m, what);
                }
            }
            // The other encoding's layout has another size: never guessed.
            const ENC other = enc == ENC::BINARY64 ? ENC::INT32_DIVISOR : ENC::BINARY64;
            check(decode_error(plain_packet(m, enc), other) == E::LENGTH_MISMATCH,
                  what + ": read as the other encoding is LENGTH_MISMATCH");
        }
        check(
            message(Msg{}, enc).size() ==
                    (enc == ENC::BINARY64 ? w::touchline_size_binary64 : w::touchline_size_int32) &&
                message(depth, enc).size() == (enc == ENC::BINARY64 ? w::market_depth_size_binary64
                                                                    : w::market_depth_size_int32),
            "decode " + e + ": synthetic sizes match the layout");
    }

    // Refusals.
    const Msg m{};
    const Bytes msg = message(m, ENC::BINARY64);
    check(decode_error(packet(msg, false, 1105, seg_fo, id_a, 204)) == E::CODE_IGNORED &&
              decode_error(packet({}, false, 1510, seg_fo, id_a, 0)) == E::CODE_IGNORED,
          "decode: other codes are CODE_IGNORED");
    check(decode_error(packet(msg, false, w::code_touchline, seg_fo, id_a, 160)) ==
              E::LENGTH_MISMATCH,
          "decode: a size field below the layout is LENGTH_MISMATCH");
    {
        Bytes longer = msg;
        longer.push_back(0);
        check(decode_error(packet(longer, false, w::code_touchline, seg_fo, id_a, 205)) ==
                  E::LENGTH_MISMATCH,
              "decode: a size field above the layout is LENGTH_MISMATCH");
        check(decode_error(packet(stored_deflate(longer), true, w::code_touchline, seg_fo, id_a,
                                  204)) == E::LENGTH_MISMATCH,
              "decode: inflating past the size field is LENGTH_MISMATCH");
        const Bytes shorter(msg.begin(), msg.end() - 1);
        check(decode_error(packet(stored_deflate(shorter), true, w::code_touchline, seg_fo, id_a,
                                  204)) == E::LENGTH_MISMATCH,
              "decode: inflating short of the size field is LENGTH_MISMATCH");
        check(decode_error(packet(from_hex(bad_block_type_3), true, w::code_touchline, seg_fo, id_a,
                                  204)) == E::INFLATE_FAILED,
              "decode: invalid raw DEFLATE is INFLATE_FAILED");
        check(decode_error(packet(from_hex(bad_trailing), true, w::code_touchline, seg_fo, id_a,
                                  204)) == E::INFLATE_FAILED,
              "decode: trailing bytes after the stream are INFLATE_FAILED");
    }
    check(decode_error(packet(msg, false, w::code_touchline, seg_fo, id_a + 1, 204)) ==
                  E::HEADER_MISMATCH &&
              decode_error(packet(msg, false, w::code_touchline, 1, id_a, 204)) ==
                  E::HEADER_MISMATCH,
          "decode: a message for another instrument or segment is HEADER_MISMATCH");
    {
        Bytes recoded = msg;
        recoded[0] = static_cast<std::uint8_t>(1500 & 0xFF);
        check(decode_error(packet(recoded, false, w::code_touchline, seg_fo, id_a, 204)) ==
                  E::HEADER_MISMATCH,
              "decode: a message code other than the packet's is HEADER_MISMATCH");
    }
    Msg v3;
    v3.version = 3;
    Msg v8;
    v8.version = 8;
    check(decode_error(plain_packet(v3)) == E::VERSION_UNSUPPORTED &&
              !decode_error(plain_packet(v8)),
          "decode: version 3 is refused, 8 is read");
    Msg counts;
    counts.code = w::code_market_depth;
    counts.bid_count = 4;
    check(decode_error(plain_packet(counts)) == E::DEPTH_COUNT_INVALID,
          "decode: 4 bid levels is DEPTH_COUNT_INVALID");
    counts.bid_count = 5;
    counts.ask_count = 6;
    check(decode_error(plain_packet(counts)) == E::DEPTH_COUNT_INVALID,
          "decode: 6 ask levels is DEPTH_COUNT_INVALID");
    Msg time;
    time.exchange_time = std::uint64_t{1} << 32;
    check(decode_error(plain_packet(time)) == E::TIME_INVALID, "decode: exchange time 2^32");
    time.exchange_time = (std::uint64_t{1} << 32) - 1;
    check(!decode_error(plain_packet(time)), "decode: exchange time 2^32 - 1 is read");
    Msg trade;
    trade.trade_time = -1;
    check(decode_error(plain_packet(trade)) == E::TIME_INVALID, "decode: negative trade time");
    trade.trade_time = std::int64_t{1} << 32;
    check(decode_error(plain_packet(trade)) == E::TIME_INVALID, "decode: trade time 2^32");
    check(decode_error(plain_packet(Msg{}, ENC::INT32_DIVISOR), ENC::INT32_DIVISOR, 0) ==
                  E::CONFIG_ENCODING_INVALID &&
              decode_error(plain_packet(Msg{}), static_cast<ENC>(2)) == E::CONFIG_ENCODING_INVALID,
          "decode: a zero divisor or an unknown encoding is refused");
    {
        std::array<std::uint8_t, 100> small{};
        const Bytes packed = compressed_packet(Msg{});
        const auto framed = ad::next_packet(packed);
        const auto r = framed.has_value()
                           ? ad::decode_packet(framed.value(), ENC::BINARY64, 0, small)
                           : ad::XtsMdResult<ad::XtsMdPacket>{framed.error()};
        check(!r.has_value() && r.error() == E::LENGTH_MISMATCH,
              "decode: a scratch buffer below the layout is LENGTH_MISMATCH");
    }
    // Invalid prices decode as nullopt (flagged downstream), not as refusals.
    Msg nan;
    nan.raw_bid_price = b64(std::numeric_limits<double>::quiet_NaN());
    const auto r = decode(plain_packet(nan));
    check(r.has_value() && !r.value().bids[0].price && r.value().asks[0].price,
          "decode: a NaN bid decodes as an invalid price");
    Msg negative;
    negative.raw_bid_price = static_cast<std::uint64_t>(static_cast<std::uint32_t>(-500));
    const auto rn = decode(plain_packet(negative, ENC::INT32_DIVISOR), ENC::INT32_DIVISOR);
    check(rn.has_value() && !rn.value().bids[0].price,
          "decode: a negative integer bid decodes as an invalid price");
    Msg sizes;
    sizes.bids[0].size = -7;
    const auto rs = decode(plain_packet(sizes));
    check(rs.has_value() && rs.value().bids[0].size.value() == -7,
          "decode: sizes are carried as sent (validity is judged downstream)");
}

// ---------------------------------------------------------------------------
// Real slices (capture 20261006_152537)
// ---------------------------------------------------------------------------

void test_real_slices()
{
    std::size_t rows_seen = 0;
    for (const Slice& s : slices) {
        const Bytes bytes = from_hex(s.bytes);
        std::span<const std::uint8_t> rest{bytes};
        int index = 0;
        while (!rest.empty()) {
            const std::string what = "real " + std::string{s.name} + " #" + std::to_string(index);
            const auto framed = ad::next_packet(rest);
            check(framed.has_value(), what + ": frames");
            if (!framed.has_value()) {
                break;
            }
            const ad::XtsMdFramedPacket& f = framed.value();
            const RealPacket* row = nullptr;
            for (const RealPacket& r : real_packets) {
                if (r.slice == s.name && r.index == index) {
                    row = &r;
                }
            }
            check(row != nullptr, what + ": expected row");
            if (row == nullptr) {
                break;
            }
            ++rows_seen;
            check(f.code == row->code && f.exchange_segment == row->segment &&
                      f.instrument_id == row->id && f.uncompressed_size == row->uncompressed_size &&
                      f.size == row->framed_size && f.deflated == (row->compressed == 1),
                  what + ": packet header");
            std::array<std::uint8_t, 512> scratch{};
            const auto p = ad::decode_packet(f, ENC::BINARY64, 0, scratch);
            if (!row->decoded) {
                check(!p.has_value() && p.error() == E::CODE_IGNORED, what + ": CODE_IGNORED");
            } else {
                check(p.has_value(), what + ": decodes as binary64");
                if (p.has_value()) {
                    const ad::XtsMdPacket& v = p.value();
                    const auto units = [](ad::XtsMdPrice x) { return x ? x->units() : 0; };
                    check(v.xts_sequence == row->sequence &&
                              v.exchange_time_seconds == row->exchange_time &&
                              units(v.bids[0].price) == row->bid_units &&
                              v.bids[0].size.value() == row->bid_size &&
                              units(v.asks[0].price) == row->ask_units &&
                              v.asks[0].size.value() == row->ask_size &&
                              units(v.last_price) == row->last_units &&
                              v.last_quantity.value() == row->last_quantity &&
                              v.cumulative_volume.value() == row->volume &&
                              v.last_trade_time_seconds == row->trade_time,
                          what + ": values (cross-checked against DhanHQ)");
                    // The venue clock is IST: exchange time within 3 s of receipt.
                    const auto ex =
                        ad::xts_md_venue_time(v.exchange_time_seconds, d::Duration{ist_offset_ns});
                    check(ex && std::llabs(s.receive_ns - ex->nanoseconds_since_epoch()) <
                                    3 * second_ns,
                          what + ": exchange time is IST seconds since 1980");
                }
                std::array<std::uint8_t, 512> scratch2{};
                const auto as_int = ad::decode_packet(f, ENC::INT32_DIVISOR, 100, scratch2);
                check(!as_int.has_value() && as_int.error() == E::LENGTH_MISMATCH,
                      what + ": the integer layout is never guessed");
            }
            rest = rest.subspan(f.size);
            ++index;
        }
    }
    check(rows_seen == std::size(real_packets), "real: every expected packet was framed");

    // Depth levels two to five are decoded and validated (not emitted).
    const auto depth = decode(from_hex(slice_plain_depth));
    bool levels = depth.has_value() && depth.value().levels == 5;
    for (std::size_t i = 0; levels && i < 5; ++i) {
        const ad::XtsMdPacket& v = depth.value();
        levels = v.bids[i].price && v.bids[i].price->units() == real_depth_bids[i].first &&
                 v.bids[i].size.value() == real_depth_bids[i].second && v.asks[i].price &&
                 v.asks[i].price->units() == real_depth_asks[i].first &&
                 v.asks[i].size.value() == real_depth_asks[i].second;
    }
    check(levels, "real: market depth levels one to five");
}

// The real slices through the adapter, in capture order.
void test_real_flow()
{
    const std::pair<std::int32_t, std::uint64_t> keys[] = {
        {40703, 101}, {40677, 102}, {40721, 103}, {40669, 104}, {40670, 105}};
    const auto config = [&keys](ENC enc) {
        ad::XtsMarketDataConfig c = make_config(enc);
        c.instruments.clear();
        for (const auto& [id, inst] : keys) {
            c.instruments.push_back({seg_fo, id, d::InstrumentId{inst}});
        }
        c.max_staleness = d::Duration{3'600 * second_ns};
        c.heartbeat_timeout = d::Duration{3'600 * second_ns};
        return c;
    };
    const auto run = [&](ad::XtsMarketDataAdapter& a, d::ManualClock& clock) {
        for (const auto& [id, inst] : keys) {
            check(!a.subscribe(d::InstrumentId{inst}), "real flow: subscribe");
        }
        clock.set_time(d::Timestamp{slices[0].receive_ns});
        std::vector<ad::XtsMdFrameReport> reports{a.translate_frame(frame(F::CONNECTED))};
        for (const Slice& s : slices) {
            clock.set_time(d::Timestamp{s.receive_ns});
            const std::string_view name = s.name == "status_1507"   ? status_event
                                          : s.name == "status_1105" ? std::string_view{"md-other"}
                                                                    : binary_event;
            reports.push_back(a.translate_frame(event(name, {from_hex(s.bytes)})));
        }
        return reports;
    };

    d::ManualClock clock{t_at(0)};
    ad::XtsMarketDataAdapter a = make_adapter(clock, config(ENC::BINARY64));
    const auto r = run(a, clock);
    expect(r[0], O::NO_EVENT, std::nullopt, "real flow: connected");
    expect(r[1], O::APPLIED, E::INSTRUMENT_UNMAPPED, "real flow: snapshot touchline");
    check(r[1].packets_applied == 2 && r[1].packets_dropped == 1 && r[1].events_applied == 6,
          "real flow: the index packet is unmapped, two instruments emit three events each: " +
              describe(r[1]));
    expect(r[2], O::NO_EVENT, std::nullopt, "real flow: snapshot depth");
    check(r[2].packets_unchanged == 1, "real flow: the depth packet repeats the touchline");
    expect(r[3], O::APPLIED, std::nullopt, "real flow: pair");
    check(r[3].packets_applied == 1 && r[3].packets_unchanged == 1 && r[3].events_applied == 3,
          "real flow: 1501 emits, the matching 1502 is unchanged: " + describe(r[3]));
    expect(r[4], O::APPLIED, std::nullopt, "real flow: multi-packet frame");
    check(r[4].packets_applied == 2 && r[4].packets_unchanged == 2 && r[4].events_applied == 6,
          "real flow: four packets, two instruments: " + describe(r[4]));
    expect(r[5], O::NO_EVENT, std::nullopt, "real flow: 1507");
    check(r[5].packets_ignored == 1, "real flow: 1507 is counted, not decoded");
    expect(r[6], O::DROPPED, E::EVENT_UNKNOWN, "real flow: an unconfigured event name");
    check(a.events_applied() == 15 && a.events_dropped() == 0 &&
              a.count(E::INSTRUMENT_UNMAPPED) == 1 && a.count(E::CODE_IGNORED) == 1 &&
              a.count(E::EVENT_UNKNOWN) == 1 && a.stale_suppressed() == 0,
          "real flow: totals");
    const std::pair<std::uint64_t, std::int64_t> prices[] = {
        {101, 1'000}, {102, 5'163'500}, {103, 1'500}, {104, 7'000'000}, {105, 1'000}};
    for (const auto& [inst, units] : prices) {
        const auto s = a.snapshot(d::InstrumentId{inst});
        check(s.has_value() && last_units(s) == units && validity(s).price_valid &&
                  validity(s).in_sequence && validity(s).not_crossed,
              "real flow: snapshot of " + std::to_string(inst));
    }
    const auto digest = a.digest();
    d::ManualClock clock2{t_at(0)};
    ad::XtsMarketDataAdapter b = make_adapter(clock2, config(ENC::BINARY64));
    run(b, clock2);
    for (const auto& [inst, units] : prices) {
        (void)units;
        (void)b.snapshot(d::InstrumentId{inst});
    }
    check(digest && b.digest() == digest, "real flow: the digest is deterministic");
    check(digest && to_hex(*digest) == golden_real_flow_digest,
          "real flow: the digest matches the independent re-computation (" +
              (digest ? to_hex(*digest) : std::string{}) + ")");

    // The same slices with the integer encoding configured: every 1501 and
    // 1502 packet is refused, nothing is emitted.
    d::ManualClock clock3{t_at(0)};
    ad::XtsMarketDataAdapter c = make_adapter(clock3, config(ENC::INT32_DIVISOR));
    run(c, clock3);
    check(c.events_applied() == 0 && c.count(E::LENGTH_MISMATCH) == 9,
          "real flow: the wrong encoding refuses every message (" +
              std::to_string(c.count(E::LENGTH_MISMATCH)) + ")");
}

// ---------------------------------------------------------------------------
// Adapter
// ---------------------------------------------------------------------------

void test_config()
{
    const d::ManualClock clock{t_at(0)};
    const auto refused = [&clock](ad::XtsMarketDataConfig c, E want, std::string_view what) {
        const auto r = ad::XtsMarketDataAdapter::create(std::move(c), clock);
        check(!r.has_value() && r.error() == want,
              "config: " + std::string{what} + " is " + std::string{ad::to_string(want)});
    };
    check(ad::XtsMarketDataAdapter::create(make_config(), clock).has_value() &&
              ad::XtsMarketDataAdapter::create(make_config(ENC::INT32_DIVISOR), clock).has_value(),
          "config: both encodings accepted");
    {
        auto c = make_config();
        c.instruments.clear();
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "no instrument");
    }
    {
        auto c = make_config();
        c.instruments[0].exchange_segment = 1;
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "a cash segment instrument");
    }
    {
        auto c = make_config();
        c.instruments[0].instrument_id = 0;
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "identifier 0");
    }
    {
        auto c = make_config();
        c.instruments[1].instrument = d::InstrumentId{inst_a};
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "an instrument twice");
    }
    {
        auto c = make_config();
        c.instruments[1].instrument_id = id_a;
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "a venue key twice");
    }
    {
        auto c = make_config();
        c.instruments[0].instrument = d::InstrumentId{0};
        refused(c, E::CONFIG_INSTRUMENTS_INVALID, "instrument 0");
    }
    {
        auto c = make_config();
        c.producer = d::ProducerId{0};
        refused(c, E::CONFIG_IDENTITY_INVALID, "producer 0");
    }
    {
        auto c = make_config();
        c.max_staleness = d::Duration{-1};
        refused(c, E::CONFIG_STALENESS_INVALID, "negative staleness");
    }
    {
        auto c = make_config();
        c.heartbeat_timeout = d::Duration{0};
        refused(c, E::CONFIG_HEARTBEAT_INVALID, "zero heartbeat");
    }
    {
        auto c = make_config();
        c.encoding = static_cast<ENC>(2);
        refused(c, E::CONFIG_ENCODING_INVALID, "an unknown encoding");
    }
    {
        auto c = make_config();
        c.divisors = {{seg_fo, 100}};
        refused(c, E::CONFIG_ENCODING_INVALID, "a divisor with binary64");
    }
    {
        auto c = make_config(ENC::INT32_DIVISOR);
        c.divisors.clear();
        refused(c, E::CONFIG_ENCODING_INVALID, "no divisor with the integer encoding");
    }
    {
        auto c = make_config(ENC::INT32_DIVISOR);
        c.divisors[0].divisor = 0;
        refused(c, E::CONFIG_ENCODING_INVALID, "a zero divisor");
    }
    {
        auto c = make_config(ENC::INT32_DIVISOR);
        c.divisors.push_back({1, 100});
        refused(c, E::CONFIG_ENCODING_INVALID, "a divisor for an unused segment");
    }
    {
        auto c = make_config(ENC::INT32_DIVISOR);
        c.divisors.push_back({seg_fo, 100});
        refused(c, E::CONFIG_ENCODING_INVALID, "a segment's divisor twice");
    }
    {
        auto c = make_config();
        c.max_frames_per_pump = 0;
        refused(c, E::CONFIG_FRAME_LIMIT_INVALID, "a zero frame budget");
        c.max_frames_per_pump = ad::max_xts_md_frames_per_pump + 1;
        refused(c, E::CONFIG_FRAME_LIMIT_INVALID, "a frame budget above the limit");
    }
    {
        auto c = make_config();
        c.event_names.clear();
        refused(c, E::CONFIG_EVENT_NAMES_INVALID, "no event name");
        c.event_names = {std::string{binary_event}, std::string{binary_event}};
        refused(c, E::CONFIG_EVENT_NAMES_INVALID, "an event name twice");
        c.event_names = {std::string{}};
        refused(c, E::CONFIG_EVENT_NAMES_INVALID, "an empty event name");
        c.event_names = {std::string(ad::max_xts_md_event_name_length + 1, 'x')};
        refused(c, E::CONFIG_EVENT_NAMES_INVALID, "an event name too long");
        c.event_names.clear();
        for (std::size_t i = 0; i <= ad::max_xts_md_event_names; ++i) {
            c.event_names.push_back("e" + std::to_string(i));
        }
        refused(c, E::CONFIG_EVENT_NAMES_INVALID, "too many event names");
    }
    {
        auto c = make_config();
        c.venue_clock_offset = d::Duration{ad::max_xts_md_clock_offset_ns + 1};
        refused(c, E::CONFIG_CLOCK_OFFSET_INVALID, "an offset beyond 14 hours");
        c.venue_clock_offset = d::Duration{-ad::max_xts_md_clock_offset_ns - 1};
        refused(c, E::CONFIG_CLOCK_OFFSET_INVALID, "an offset beyond -14 hours");
        c.venue_clock_offset = d::Duration{-ad::max_xts_md_clock_offset_ns};
        check(ad::XtsMarketDataAdapter::create(c, clock).has_value(),
              "config: an offset of exactly -14 hours is accepted");
    }
}

void test_frames()
{
    Rig r;
    check(!r.a.subscribe(d::InstrumentId{inst_a}) && !r.a.subscribe(d::InstrumentId{inst_b}),
          "frames: subscribe");
    expect(r.send(plain_packet(Msg{})), O::DROPPED, E::NOT_CONNECTED,
           "frames: an event before CONNECTED");
    expect(r.a.translate_frame(frame(F::HEARTBEAT)), O::DROPPED, E::NOT_CONNECTED,
           "frames: a keep-alive before CONNECTED");
    check(r.a.events_applied() == 0, "frames: nothing applied before CONNECTED");
    expect(r.connect(), O::NO_EVENT, std::nullopt, "frames: CONNECTED");
    expect(r.a.translate_frame(frame(F::HEARTBEAT)), O::NO_EVENT, std::nullopt,
           "frames: keep-alive");
    expect(r.send(plain_packet(Msg{}), "joined"), O::DROPPED, E::EVENT_UNKNOWN,
           "frames: an unconfigured event name");
    expect(r.a.translate_frame(event(binary_event, {})), O::DROPPED, E::ATTACHMENT_MISSING,
           "frames: a configured event without an attachment");
    expect(r.send(Bytes{}), O::DROPPED, E::PACKET_TOO_SHORT, "frames: an empty attachment");
    check(r.a.events_applied() == 0, "frames: nothing applied from refused frames");

    // A good packet, then one that cannot be framed: the first is applied,
    // the rest of the attachment is dropped.
    Bytes bad = plain_packet(Msg{});
    bad[0] = 9;
    const auto mixed = r.send(join({plain_packet(Msg{}), bad, plain_packet(Msg{})}));
    expect(mixed, O::APPLIED, E::COMPRESSION_FLAG_INVALID, "frames: good packet then a bad flag");
    check(mixed.packets_applied == 1 && mixed.packets_dropped == 1 && mixed.events_applied == 3,
          "frames: the packet after the bad one is not framed: " + describe(mixed));

    // Two attachments are both read.
    Msg b;
    b.id = id_b;
    const auto two = r.a.translate_frame(event(binary_event, {plain_packet(b), Bytes{0x01}}));
    expect(two, O::APPLIED, E::PACKET_TOO_SHORT, "frames: two attachments");
    check(two.packets_applied == 1 && two.packets_dropped == 1, "frames: both attachments read");

    // Unmapped, unsubscribed, and ignored packets.
    Msg unmapped;
    unmapped.id = 4004;
    expect(r.send(plain_packet(unmapped)), O::DROPPED, E::INSTRUMENT_UNMAPPED,
           "frames: an unmapped instrument");
    Msg unsubscribed;
    unsubscribed.id = id_c;
    const auto refused = r.send(plain_packet(unsubscribed));
    expect(refused, O::DROPPED, E::EVENT_REFUSED, "frames: a mapped but unsubscribed instrument");
    check(refused.error == ME::NOT_SUBSCRIBED && refused.events_dropped == 3,
          "frames: its events are refused by the port");
    const auto ignored = r.send(packet(Bytes(10, 0), false, 1105, seg_fo, id_a, 10), status_event);
    expect(ignored, O::NO_EVENT, std::nullopt, "frames: 1105 is ignored");
    check(ignored.packets_ignored == 1 && r.a.count(E::CODE_IGNORED) == 1,
          "frames: ignored codes are counted");
    check(r.a.count(E::EVENT_UNKNOWN) == 1 && r.a.count(E::ATTACHMENT_MISSING) == 1 &&
              r.a.count(E::PACKET_TOO_SHORT) == 2 && r.a.count(E::COMPRESSION_FLAG_INVALID) == 1 &&
              r.a.count(E::INSTRUMENT_UNMAPPED) == 1 && r.a.count(E::EVENT_REFUSED) == 1 &&
              r.a.count(E::NOT_CONNECTED) == 2,
          "frames: every refusal is counted");
}

void test_emission()
{
    Rig r;
    r.open();
    std::uint64_t events = 0;
    const auto sent = [&r, &events](const Msg& m, std::uint64_t want, std::string_view what) {
        const auto rep = r.send(plain_packet(m));
        const std::uint64_t got = r.a.events_applied() - events;
        events = r.a.events_applied();
        check(got == want, "emission: " + std::string{what} + ": want " + std::to_string(want) +
                               " events, got " + std::to_string(got) + " (" + describe(rep) + ")");
        return rep;
    };
    Msg m;
    sent(m, 3, "first packet emits TRADE, BEST_BID, BEST_ASK");
    const auto same = sent(m, 0, "the same packet again");
    expect(same, O::NO_EVENT, std::nullopt, "emission: unchanged packet");
    check(same.packets_unchanged == 1, "emission: counted as unchanged");
    Msg depth = m;
    depth.code = w::code_market_depth;
    depth.sequence = 50;
    sent(depth, 0, "a 1502 with the same level one");
    m.sequence = 101;
    m.bids[0].units = 1'000'100;
    sent(m, 1, "a bid price change");
    m.asks[0].size = 61;
    sent(m, 1, "an ask size change");
    depth.asks[0].size = 61;  // Only the bid differs from now on.
    depth.sequence = 51;
    depth.bids[0].units = 999'900;
    depth.exchange_time = ets0 - 1;
    sent(depth, 0, "a bid change one second older");
    check(r.a.stale_suppressed() == 1, "emission: the late bid is counted as stale");
    depth.exchange_time = ets0;
    sent(depth, 1, "a bid change in the same second (first arrival wins)");
    m.volume += 10;
    sent(m, 2, "a trade (volume) and the bid back from the 1501");
    m.trade_time += 1;
    sent(m, 1, "the same volume at a later trade time");
    Msg older = m;
    older.sequence = 102;
    older.volume -= 10;
    sent(older, 0, "a lower volume is not a trade");
    m.sequence = 103;
    m.exchange_time = ets0 + 1;
    m.volume += 5;
    m.bids[0].units = 1'000'200;
    m.asks[0].units = 1'000'700;
    sent(m, 3, "a trade and both sides");
    check(validity(r.snap()).price_valid && validity(r.snap()).in_sequence,
          "emission: the state is valid");

    // Feed sequences are the adapter's, 1 for the first event: every event of
    // instrument a so far took the next one.
    const auto header = d::ContractHeader::create(d::ContractId{9'000}, d::ProducerId{1},
                                                  d::SequenceNumber{1}, t_at(0));
    const auto ev = [&header](std::uint64_t seq) {
        return d::MarketEvent::create(header.value(), d::InstrumentId{inst_a}, T::TRADE,
                                      d::Price::from_units(1'000'000), d::Quantity{1}, t_at(0),
                                      t_at(0), d::SequenceNumber{seq})
            .value();
    };
    check(r.a.on_event(ev(events)) == ME::SEQUENCE_REGRESSION,
          "emission: the last feed sequence equals the number of events");
    check(!r.a.on_event(ev(events + 1)), "emission: the next feed sequence is accepted");
}

void test_venue_sequence()
{
    Rig r;
    r.open();
    Msg m;
    m.sequence = 10;
    expect(r.send(plain_packet(m)), O::APPLIED, std::nullopt, "sequence: 1501 at 10");
    Msg back = m;
    back.sequence = 9;
    back.bids[0].units += 100;
    expect(r.send(plain_packet(back)), O::DROPPED, E::XTS_SEQUENCE_REGRESSION,
           "sequence: 1501 at 9");
    check(!validity(r.snap()).in_sequence && r.a.count(E::XTS_SEQUENCE_REGRESSION) == 1,
          "sequence: the regression marks the instrument out of sequence");
    Msg depth = m;
    depth.code = w::code_market_depth;
    depth.sequence = 5;
    depth.asks[0].units += 100;
    expect(r.send(plain_packet(depth)), O::APPLIED, std::nullopt,
           "sequence: 1502 numbers are tracked apart from 1501");
    check(validity(r.snap()).in_sequence, "sequence: the next applied event restores sequence");
    Msg repeat = m;
    repeat.bids[0].units += 200;
    expect(r.send(plain_packet(repeat)), O::APPLIED, std::nullopt,
           "sequence: a repeated number is not a regression");
}

void test_port_rules()
{
    Rig r;
    check(r.a.subscribe(d::InstrumentId{0}) == ME::INVALID_INSTRUMENT,
          "port: instrument 0 is refused");
    r.open();
    check(r.a.subscribe(d::InstrumentId{inst_a}) == ME::ALREADY_SUBSCRIBED,
          "port: subscribe twice");
    check(!r.snap().has_value() && r.snap().error() == ME::NO_DATA, "port: no data yet");
    check(!r.a.snapshot(d::InstrumentId{inst_c}).has_value() &&
              r.a.snapshot(d::InstrumentId{inst_c}).error() == ME::NOT_SUBSCRIBED,
          "port: snapshot of an unsubscribed instrument");
    r.send(plain_packet(Msg{}));
    const auto s = r.snap();
    check(s.has_value() && last_units(s) == 1'000'200 && validity(s).price_valid &&
              validity(s).in_sequence && validity(s).not_crossed,
          "port: a valid state");
    r.at(staleness_ns);
    check(validity(r.snap()).price_valid, "port: valid at the staleness limit");
    r.at(staleness_ns + 1);
    check(!validity(r.snap()).price_valid, "port: stale one nanosecond past the limit");
    r.at(staleness_ns + 2);
    Msg nan;
    nan.raw_bid_price = b64(std::numeric_limits<double>::quiet_NaN());
    r.send(plain_packet(nan));
    check(!validity(r.snap()).price_valid, "port: an invalid bid flags the state invalid");
    r.send(plain_packet(Msg{}));
    check(validity(r.snap()).price_valid, "port: a valid bid restores it");
    Msg crossed;
    crossed.bids[0].units = 1'000'600;
    r.send(plain_packet(crossed));
    check(!validity(r.snap()).not_crossed, "port: a crossed book is flagged");
    Msg zero;
    zero.last_units = 0;
    zero.volume += 1;
    r.send(plain_packet(zero));
    check(!validity(r.snap()).price_valid && last_units(r.snap()) == 1'000'200,
          "port: a zero trade price is invalid and the previous price is kept");
}

void test_gaps()
{
    Rig r;
    r.open();
    Msg m;
    m.sequence = 10;
    r.send(plain_packet(m));
    r.at(heartbeat_ns);
    expect(r.a.check_liveness(), O::NO_EVENT, std::nullopt, "gaps: alive at the timeout");
    {
        // Every event frame counts as a sign of life.
        Rig live;
        live.open();
        live.send(plain_packet(m));
        live.at(heartbeat_ns - 1);
        live.send(plain_packet(m));
        live.at(2 * heartbeat_ns - 2);
        expect(live.a.check_liveness(), O::NO_EVENT, std::nullopt,
               "gaps: an event frame restarts the heartbeat deadline");
    }
    r.at(heartbeat_ns + 1);
    const auto late = r.send(plain_packet(m));
    expect(late, O::GAP, E::HEARTBEAT_TIMEOUT, "gaps: silence past the timeout");
    check(late.events_applied == 0 && r.a.awaiting_fresh_data(d::InstrumentId{inst_a}) &&
              !r.a.connected(),
          "gaps: the revealing frame is not applied; data awaits a new connection");
    check(!validity(r.snap()).price_valid && !validity(r.snap()).in_sequence,
          "gaps: the state is invalid after a gap");
    expect(r.send(plain_packet(m)), O::DROPPED, E::NOT_CONNECTED, "gaps: closed until CONNECTED");
    expect(r.connect(), O::NO_EVENT, std::nullopt, "gaps: reconnect");
    // Memory and venue numbers were forgotten: an older number and the same
    // values emit again.
    Msg again = m;
    again.sequence = 3;
    const auto fresh = r.send(plain_packet(again));
    expect(fresh, O::APPLIED, std::nullopt, "gaps: fresh data after the gap");
    check(fresh.events_applied == 3 && !r.a.awaiting_fresh_data(d::InstrumentId{inst_a}) &&
              validity(r.snap()).price_valid && validity(r.snap()).in_sequence,
          "gaps: fresh data ends the wait");
    check(r.a.awaiting_fresh_data(d::InstrumentId{inst_b}),
          "gaps: an instrument without fresh data still waits");
    expect(r.connect(), O::GAP, E::RECONNECTED, "gaps: CONNECTED on an open connection");
    check(r.a.connected(), "gaps: the new connection is open");
    expect(r.a.translate_frame(frame(F::DISCONNECTED)), O::GAP, E::DISCONNECTED,
           "gaps: DISCONNECTED");
    expect(r.a.check_liveness(), O::DROPPED, E::NOT_CONNECTED, "gaps: liveness while closed");
    expect(r.connect(), O::NO_EVENT, std::nullopt, "gaps: reconnect again");
    expect(r.a.translate_frame(frame(static_cast<F>(ad::socketio_frame_kind_count))), O::GAP,
           E::FRAME_KIND_INVALID, "gaps: an unknown frame kind");
    check(r.a.gaps() == 4, "gaps: counted");
    // A heartbeat timeout found by a snapshot.
    expect(r.connect(), O::NO_EVENT, std::nullopt, "gaps: reconnect for snapshot timeout");
    r.send(plain_packet(again));
    r.at(heartbeat_ns * 3);
    check(!validity(r.snap()).price_valid && !r.a.connected() && r.a.gaps() == 5,
          "gaps: a snapshot past the timeout declares the gap");
}

void test_latches()
{
    {
        Rig r;
        r.open();
        r.at(10);
        r.send(plain_packet(Msg{}));
        r.at(5);
        const auto back = r.send(plain_packet(Msg{}));
        check(back.outcome == O::ADAPTER_FAILED && back.error == ME::CLOCK_REGRESSION &&
                  r.a.failed(),
              "latch: a clock regression latches");
        r.at(20);
        check(r.a.subscribe(d::InstrumentId{inst_c}) == ME::ADAPTER_FAILED &&
                  !r.snap().has_value() && r.snap().error() == ME::ADAPTER_FAILED &&
                  r.a.check_liveness().outcome == O::ADAPTER_FAILED,
              "latch: every later call fails");
        MockTransport t;
        const auto p = r.a.pump(t);
        check(!p.has_value() && p.error() == ME::ADAPTER_FAILED, "latch: pump fails");
    }
    {
        auto c = make_config();
        c.first_contract_id = d::ContractId{std::numeric_limits<std::uint64_t>::max()};
        Rig r{c};
        r.open();
        const auto rep = r.send(plain_packet(Msg{}));
        check(rep.outcome == O::ADAPTER_FAILED && rep.error == ME::IDENTITY_EXHAUSTED &&
                  r.a.events_applied() == 1,
              "latch: contract identity exhaustion latches after the last ID");
    }
}

void test_pump()
{
    auto c = make_config();
    c.max_frames_per_pump = 3;
    Rig r{c};
    check(!r.a.subscribe(d::InstrumentId{inst_a}), "pump: subscribe");
    MockTransport t;
    check(t.open(ad::SocketIoSubscription{}) == ad::SocketIoOpenStatus::STARTED,
          "pump: mock transport opens (no socket)");
    Msg m2;
    m2.sequence = 101;
    m2.bids[0].units += 100;
    t.frames.push_back(frame(F::CONNECTED));
    t.frames.push_back(event(binary_event, {plain_packet(Msg{})}));
    t.frames.push_back(event("joined", {}));
    t.frames.push_back(event(binary_event, {compressed_packet(m2)}));
    t.frames.push_back(frame(F::HEARTBEAT));
    const auto first = r.a.pump(t);
    check(first.has_value() && first.report() == ad::XtsMdPumpReport{3, 1, 0, 1, 0, 0, 0, 3, 0},
          "pump: the budget stops at three frames");
    const auto second = r.a.pump(t);
    check(second.has_value() && second.report() == ad::XtsMdPumpReport{2, 0, 0, 1, 0, 0, 0, 1, 0},
          "pump: the rest on the next call");
    const auto third = r.a.pump(t);
    check(third.has_value() && third.report().frames == 0, "pump: nothing pending");
}

void test_digest_and_int32()
{
    const auto run = [](ENC enc, std::int64_t bid) {
        Rig r{make_config(enc)};
        r.open();
        Msg m;
        m.bids[0].units = bid;
        r.send(compressed_packet(m, enc));
        r.at(1);
        const auto s = r.snap();
        return std::make_pair(r.a.digest(), last_units(s));
    };
    const auto a1 = run(ENC::BINARY64, 1'000'000);
    const auto a2 = run(ENC::BINARY64, 1'000'000);
    const auto b = run(ENC::BINARY64, 999'900);
    check(a1.first && a1.first == a2.first && a1.first != b.first,
          "digest: same input, same digest; different input, different digest");
    const auto i = run(ENC::INT32_DIVISOR, 1'000'000);
    check(i.second == 1'000'200 && i.first == a1.first,
          "int32: the integer encoding yields the same events and digest");
}

void test_socketio_port()
{
    const ad::SocketIoFrame text{F::EVENT, "order", "{}"};
    check(text.attachments.empty(), "port: a text event has no attachments");
    ad::SocketIoFrame with = text;
    with.attachments.push_back(Bytes{1, 2, 3});
    check(!(with == text) && with.attachments.size() == 1,
          "port: attachments take part in equality");
}

// ---------------------------------------------------------------------------
// Sink (TPLAT-086)
// ---------------------------------------------------------------------------

class RecordingSink final : public md::MarketEventSink {
  public:
    void on_applied(const d::MarketEvent& event) noexcept override { applied.push_back(event); }
    void on_unchanged(d::InstrumentId instrument, d::Timestamp receive_time) noexcept override
    {
        unchanged.emplace_back(instrument.value(), receive_time);
    }
    void on_gap() noexcept override { ++gaps; }

    std::vector<d::MarketEvent> applied;
    std::vector<std::pair<std::uint64_t, d::Timestamp>> unchanged;
    int gaps = 0;
};

// The same frames, with or without a sink; returns the digest.
std::optional<d::Sha256Digest> sink_session(md::MarketEventSink* sink)
{
    auto c = make_config();
    c.sink = sink;
    Rig r{c};
    r.open();
    Msg m;
    for (std::uint64_t i = 1; i <= 4; ++i) {
        r.at(static_cast<std::int64_t>(i) * 100);
        m.sequence = 100 + i;
        if (i != 3) {
            m.bids[0].units += 100;  // Packet 3 is unchanged.
        }
        r.send(plain_packet(m));
        Msg c_msg;
        c_msg.id = id_c;
        r.send(plain_packet(c_msg));
        (void)r.snap();
    }
    (void)r.a.translate_frame(frame(F::DISCONNECTED));
    return r.a.digest();
}

void test_sink()
{
    check(make_config().sink == nullptr, "sink: none unless configured");
    RecordingSink sink;
    auto c = make_config();
    c.sink = &sink;
    Rig r{c};
    r.open();
    check(sink.applied.empty() && sink.gaps == 0, "sink: nothing reported before a packet");
    r.at(10);
    Msg m;
    const auto first = r.send(plain_packet(m));
    check(first.events_applied == 3 && sink.applied.size() == 3,
          "sink: every applied event reported");
    if (sink.applied.size() == 3) {
        const T want[] = {T::TRADE, T::BEST_BID, T::BEST_ASK};
        for (std::size_t i = 0; i < 3; ++i) {
            const d::MarketEvent& e = sink.applied[i];
            check(e.type() == want[i] && e.instrument() == d::InstrumentId{inst_a} &&
                      e.feed_sequence() == d::SequenceNumber{i + 1} &&
                      e.receive_time() == t_at(10) &&
                      e.header().producer() == d::ProducerId{producer},
                  "sink: reported event " + std::to_string(i) + " is the applied event");
        }
        check(sink.applied[1].price() == d::Price::from_units(1'000'000) &&
                  sink.applied[1].size() == d::Quantity{50},
              "sink: reported values");
    }
    // The same packet again: unchanged, reported with its instrument and time.
    r.at(20);
    m.sequence = 101;
    const auto same = r.send(plain_packet(m));
    check(same.packets_unchanged == 1 && sink.applied.size() == 3 && sink.unchanged.size() == 1 &&
              sink.unchanged[0].first == inst_a && sink.unchanged[0].second == t_at(20),
          "sink: an unchanged packet is reported as unchanged");
    // Only the changed bid is emitted and reported.
    r.at(30);
    m.sequence = 102;
    m.bids[0].units += 100;
    (void)r.send(plain_packet(m));
    check(sink.applied.size() == 4 && sink.applied[3].type() == T::BEST_BID &&
              sink.unchanged.size() == 1,
          "sink: a partly changed packet reports its applied events only");
    // A mapped instrument that is not subscribed: refused, never reported,
    // never unchanged.
    Msg other;
    other.id = id_c;
    (void)r.send(plain_packet(other));
    other.sequence = 101;
    (void)r.send(plain_packet(other));
    check(sink.applied.size() == 4 && sink.unchanged.size() == 1,
          "sink: refused events are not reported");
    // A stale (older second) bid change is unchanged for the sink.
    Msg late = m;
    late.sequence = 103;
    late.exchange_time = ets0 - 1;
    late.bids[0].units += 100;
    (void)r.send(plain_packet(late));
    check(r.a.stale_suppressed() == 1 && sink.applied.size() == 4 && sink.unchanged.size() == 2,
          "sink: a suppressed late packet is reported unchanged");
    // Direct events are not feed observations.
    const auto direct = d::MarketEvent::create(
        sink.applied.at(0).header(), d::InstrumentId{inst_a}, T::TRADE,
        d::Price::from_units(1'000'100), d::Quantity{1}, t_at(30), t_at(30), d::SequenceNumber{50});
    check(!r.a.on_event(direct.value()) && sink.applied.size() == 4,
          "sink: direct events are not reported");

    // Gaps, then a latch (reported once).
    expect(r.a.translate_frame(frame(F::DISCONNECTED)), O::GAP, E::DISCONNECTED,
           "sink: disconnect");
    check(sink.gaps == 1, "sink: a gap reported");
    expect(r.connect(), O::NO_EVENT, std::nullopt, "sink: reconnect");
    expect(r.connect(), O::GAP, E::RECONNECTED, "sink: unannounced reconnect");
    check(sink.gaps == 2, "sink: a reconnect gap reported");
    r.at(5);
    check(r.a.check_liveness().outcome == O::ADAPTER_FAILED, "sink: latched");
    (void)r.a.check_liveness();
    check(sink.gaps == 3, "sink: the first latch reported once");

    // The sink observes only: the digest is the same with and without it.
    RecordingSink observer;
    const auto with = sink_session(&observer);
    const auto without = sink_session(nullptr);
    check(with && without && *with == *without && observer.applied.size() == 5 &&
              observer.unchanged.size() == 1 && observer.gaps == 1,
          "sink: identical digests with and without a sink");
}

// ---------------------------------------------------------------------------
// Citations
// ---------------------------------------------------------------------------

void test_citations()
{
    std::map<std::string_view, std::uint32_t> cited;
    for (const ad::XtsMdWireCitation& c : ad::xts_md_wire_citations) {
        check(!c.name.empty() && cited.emplace(c.name, c.value).second,
              "citation: distinct name " + std::string{c.name});
        check(c.label == "UNCONFIRMED", "citation: " + std::string{c.name} + " is UNCONFIRMED");
        check(c.open_questions[0] == "Q04" && c.open_questions[1] == "Q21" &&
                  c.questionnaire_items[0] == "XTS-29",
              "citation: " + std::string{c.name} + " cites Q04, Q21, and XTS-29");
    }
    check(cited.size() == ad::xts_md_wire_citation_count, "citation: count");

    // Each constant the decoder uses is cited with its value.
    const std::pair<std::string_view, std::size_t> used[] = {
        {"little_endian", w::little_endian},
        {"packet_flag_offset", w::packet_flag_offset},
        {"packet_code_offset", w::packet_code_offset},
        {"packet_segment_offset", w::packet_segment_offset},
        {"packet_instrument_offset", w::packet_instrument_offset},
        {"packet_uncompressed_size_offset", w::packet_uncompressed_size_offset},
        {"packet_compressed_size_offset", w::packet_compressed_size_offset},
        {"plain_header_size", w::plain_header_size},
        {"compressed_header_size", w::compressed_header_size},
        {"flag_plain", w::flag_plain},
        {"flag_raw_deflate", w::flag_raw_deflate},
        {"code_touchline", w::code_touchline},
        {"code_market_depth", w::code_market_depth},
        {"message_code_offset", w::message_code_offset},
        {"message_version_offset", w::message_version_offset},
        {"message_sequence_offset", w::message_sequence_offset},
        {"message_segment_offset", w::message_segment_offset},
        {"message_instrument_offset", w::message_instrument_offset},
        {"message_exchange_time_offset", w::message_exchange_time_offset},
        {"message_body_offset", w::message_body_offset},
        {"min_message_version", w::min_message_version},
        {"row_size_offset", w::row_size_offset},
        {"row_price_offset", w::row_price_offset},
        {"row_bytes_binary64", w::row_bytes_binary64},
        {"row_bytes_int32", w::row_bytes_int32},
        {"depth_levels", w::depth_levels},
        {"depth_count_bytes", w::depth_count_bytes},
        {"binary64_last_price_offset", w::binary64_last_price_offset},
        {"binary64_last_quantity_offset", w::binary64_last_quantity_offset},
        {"binary64_volume_offset", w::binary64_volume_offset},
        {"binary64_trade_time_offset", w::binary64_trade_time_offset},
        {"binary64_trade_block_bytes", w::binary64_trade_block_bytes},
        {"int32_last_price_offset", w::int32_last_price_offset},
        {"int32_last_quantity_offset", w::int32_last_quantity_offset},
        {"int32_volume_offset", w::int32_volume_offset},
        {"int32_trade_time_offset", w::int32_trade_time_offset},
        {"int32_trade_block_bytes", w::int32_trade_block_bytes},
        {"touchline_size_binary64", w::touchline_size_binary64},
        {"market_depth_size_binary64", w::market_depth_size_binary64},
        {"touchline_size_int32", w::touchline_size_int32},
        {"market_depth_size_int32", w::market_depth_size_int32},
        {"epoch_1980_unix_seconds", w::epoch_1980_unix_seconds},
        {"segment_derivatives", w::segment_derivatives},
    };
    check(std::size(used) == ad::xts_md_wire_citation_count, "citation: every constant listed");
    for (const auto& [name, value] : used) {
        const auto found = cited.find(name);
        check(found != cited.end() && found->second == value,
              "citation: " + std::string{name} + " is cited with its value");
    }
    // The measured binary64 sizes (capture 20261006_152537).
    check(w::touchline_size_binary64 == 204 && w::market_depth_size_binary64 == 432,
          "citation: binary64 sizes as measured");
}

// ---------------------------------------------------------------------------
// Source scans: no network, host names, endpoint paths, ambient time, I/O,
// threads, randomness, or assert; only the allowed includes; no string
// literal in the adapter sources
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
    // Ambient time.
    "system_clock", "steady_clock", "high_resolution_clock", "utc_clock", "file_clock", "<chrono>",
    "<ctime>", "<time.h>", "std::time(", "timespec_get", "gettimeofday", "clock_gettime",
    "GetSystemTime", "GetTickCount", "QueryPerformanceCounter", "SystemClock",
    // File I/O and environment.
    "<windows.h>", "<fstream>", "<iostream>", "<cstdio>", "<stdio.h>", "<filesystem>", "<io.h>",
    "<unistd.h>", "fopen", "CreateFile", "getenv", "printf", "std::cout",
    // Network (ADR-0004 E4).
    "<winsock", "<ws2", "<sys/socket.h>", "<netinet", "<netdb.h>", "WSAStartup", "socket(",
    "getaddrinfo", "gethostbyname", "WinHttp", "InternetOpen", "curl_", "<curl", "localhost",
    "127.0.0.1", "websocketpp", "boost/asio", "<asio", "<boost/", "ixwebsocket", "uWebSockets",
    "<zlib", "zlib.h", "inflateInit",
    // Threads and randomness.
    "<thread>", "std::thread", "std::jthread", "<mutex>", "<atomic>", "<future>", "std::async",
    "CreateThread", "_beginthread", "<condition_variable>", "<random>", "rand(", "random_device",
    "mt19937",
    // Debug-only checks; unchecked byte reinterpretation.
    "<cassert>", "reinterpret_cast", "memcpy", "<cstring>",
    // No execution path, no other adapter.
    "ExecutionRequest", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/execution/", "trading_platform/orchestration/",
    "trading_platform/kill_switch/", "trading_platform/reconciliation/", "trading_platform/replay/",
    "trading_platform/observability/", "trading_platform/shadow/", "trading_platform/sandbox/",
    "xts_rest_translator", "http_transport_port", "xts_socketio_translator",
    "dhan_market_data_adapter", "dhan_feed_transport_port", "recorded_market_data",
    "OperatorConsole", "submit"};

std::string lower(std::string_view text)
{
    std::string out{text};
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The string literals of a source text (escape sequences kept as written).
std::vector<std::string> string_literals(const std::string& text)
{
    std::vector<std::string> out;
    bool in_line_comment = false;
    bool in_block_comment = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (in_line_comment) {
            in_line_comment = c != '\n';
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (c == '/' && next == '/') {
            in_line_comment = true;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            continue;
        }
        if (c == '\'') {
            i += (next == '\\') ? 3 : 2;  // A character literal.
            continue;
        }
        if (c != '"') {
            continue;
        }
        std::string literal;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                literal.push_back(text[i++]);
            }
            literal.push_back(text[i]);
        }
        out.push_back(literal);
    }
    return out;
}

bool upper_name(std::string_view s)
{
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

bool citation_id(std::string_view s)
{
    const auto digits2 = [](std::string_view t) {
        return t.size() == 2 && std::isdigit(static_cast<unsigned char>(t[0])) != 0 &&
               std::isdigit(static_cast<unsigned char>(t[1])) != 0;
    };
    return s.empty() || (s.size() == 3 && s[0] == 'Q' && digits2(s.substr(1))) ||
           (s.size() == 6 && s.starts_with("XTS-") && digits2(s.substr(4)));
}

// A literal that could be a URL, host name, or endpoint path.
bool location_like(std::string_view literal)
{
    if (literal.find("://") != std::string_view::npos || literal.starts_with("/") ||
        literal.starts_with("\\")) {
        return true;
    }
    for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        if (literal[i] == '.' && std::isalnum(static_cast<unsigned char>(literal[i - 1])) != 0 &&
            std::isalpha(static_cast<unsigned char>(literal[i + 1])) != 0) {
            return true;  // host.name
        }
    }
    return false;
}

std::vector<std::string> findings_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    constexpr std::string_view runtime_assert = "assert(";
    constexpr std::string_view compile_time = "static_";
    for (std::size_t pos = text.find(runtime_assert); pos != std::string::npos;
         pos = text.find(runtime_assert, pos + 1)) {
        if (pos < compile_time.size() ||
            std::string_view{text}.substr(pos - compile_time.size(), compile_time.size()) !=
                compile_time) {
            found.emplace_back(runtime_assert);
        }
    }
    const std::string folded = lower(text);
    for (const std::string_view word :
         {"http://", "https://", "wss://", "ws://", ".com", ".net", ".in/", ".io/", "/v2/",
          "binarymarketdata", "/marketdata", "jainam", "symphonyfintech"}) {
        if (folded.find(word) != std::string::npos) {
            found.emplace_back(word);
        }
    }
    for (const std::string& literal : string_literals(text)) {
        if (location_like(literal)) {
            found.push_back("literal \"" + literal + "\"");
        }
    }
    return found;
}

void check_includes(const std::filesystem::path& file, const std::string& text)
{
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line == "#include <trading_platform/market_data/market_data_port.hpp>" ||
                line == "#include <trading_platform/audit/sha256.hpp>" ||
                line == "#include <trading_platform/adapters/socketio_transport_port.hpp>" ||
                line == "#include <trading_platform/adapters/raw_inflate.hpp>" ||
                line == "#include <trading_platform/adapters/xts_market_data_adapter.hpp>";
            check(allowed, "scan: allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "scan: no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform" / "adapters";
    const auto inflate_header = inc / "raw_inflate.hpp";
    const auto adapter_header = inc / "xts_market_data_adapter.hpp";
    const auto dir = root / "src" / "adapter_xts_market_data";
    const auto inflate_source = dir / "raw_inflate.cpp";
    const auto adapter_source = dir / "xts_market_data_adapter.cpp";
    const auto cmake = dir / "CMakeLists.txt";

    for (const auto& file :
         {inflate_header, adapter_header, inflate_source, adapter_source, cmake}) {
        const std::string text = read_text(file);
        for (const std::string& finding : findings_in(text)) {
            check(false, "scan: '" + finding + "' in " + file.string());
        }
        check_includes(file, text);
    }

    // The sources have no string literal: every wire value comes from a cited
    // constant in the header.
    check(string_literals(read_text(adapter_source)).empty() &&
              string_literals(read_text(inflate_source)).empty(),
          "scan: no string literal in the sources");

    // Header literals: citation names, citation identifiers, the label, and
    // enum names only (no event name: those are injected).
    std::set<std::string_view> cited;
    for (const ad::XtsMdWireCitation& c : ad::xts_md_wire_citations) {
        cited.insert(c.name);
    }
    for (const std::string& literal : string_literals(read_text(adapter_header))) {
        const bool allowed = cited.contains(literal) || citation_id(literal) || upper_name(literal);
        check(allowed, "scan: header literal is cited or a name: \"" + literal + "\"");
    }
    for (const std::string& literal : string_literals(read_text(inflate_header))) {
        check(upper_name(literal), "scan: inflate header literal is an enum name: " + literal);
    }

    // The target links domain_contracts, market_data_api, and audit_api only.
    const std::string cm = lower(read_text(cmake));
    for (const std::string_view lib : {"ws2_32",
                                       "wsock32",
                                       "winhttp",
                                       "wininet",
                                       "curl",
                                       "httpapi",
                                       "websocket",
                                       "ssl",
                                       "zlib",
                                       "execution_api",
                                       "orchestration",
                                       "kill_switch",
                                       "rms",
                                       "xts_sandbox",
                                       "adapter_xts_rest",
                                       "adapter_xts_socketio",
                                       "adapter_dhan_market_data",
                                       "adapter_recorded_market_data",
                                       "adapter_sim_matcher",
                                       "adapter_system_clock"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: adapter_xts_market_data does not link " + std::string{lib});
    }
    for (const std::string_view lib : {"domain_contracts", "market_data_api", "audit_api"}) {
        check(cm.find(std::string{"        "} + std::string{lib} + "\n") != std::string::npos,
              "scan: adapter_xts_market_data links " + std::string{lib});
    }

    // Nothing in production includes the adapter or the inflater (only tests
    // use them until a composition root wires them, ADR-0004 E2).
    std::size_t scanned = 0;
    for (const auto& top : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(top, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            std::error_code eq;
            if (std::filesystem::equivalent(it->path(), inflate_header, eq) ||
                std::filesystem::equivalent(it->path(), adapter_header, eq) ||
                std::filesystem::equivalent(it->path(), inflate_source, eq) ||
                std::filesystem::equivalent(it->path(), adapter_source, eq)) {
                continue;
            }
            ++scanned;
            const std::string text = read_text(it->path());
            check(text.find("adapters/xts_market_data_adapter.hpp") == std::string::npos &&
                      text.find("adapters/raw_inflate.hpp") == std::string::npos,
                  "scan: no adapter or inflater include in " + it->path().string());
        }
        check(!ec, "scan: production tree scanned: " + top.string());
    }
    check(scanned > 30u, "scan: production sources scanned (" + std::to_string(scanned) + ")");

    // This test names no host: every "://" in it is a scan token or control.
    const std::string self = read_text(root / "tests" / "test_xts_market_data.cpp");
    for (std::size_t pos = self.find("://"); pos != std::string::npos;
         pos = self.find("://", pos + 3)) {
        std::size_t end = pos + 3;
        while (end < self.size() && self[end] != '"' && self[end] != '/' && self[end] != ' ') {
            ++end;
        }
        const std::string host = self.substr(pos + 3, end - pos - 3);
        if (host.empty() || host == "\")" || host.front() == '"' || host == "\"," ||
            host.front() == ',') {
            continue;  // The scan tokens themselves.
        }
        check(host.ends_with(".test") || host.ends_with(".invalid") || host.ends_with(".example"),
              "scan: test host is reserved: " + host);
    }

    // Positive and negative controls.
    check(!findings_in("auto u = \"wss" + std::string{"://"} + "feed.example.com/stream\";\n")
               .empty(),
          "scan: detects a URL (positive control)");
    check(!findings_in("const char* h = \"feed.venue-synthetic.test\";\n").empty(),
          "scan: detects a host name literal (positive control)");
    check(
        !findings_in("const char* p = \"/apibinary" + std::string{"marketdata"} + "\";\n").empty(),
        "scan: detects the market-data path (positive control)");
    check(!findings_in("#include <winsock2.h>\n").empty(),
          "scan: detects a network header (positive control)");
    check(!findings_in("#include <zlib.h>\n").empty(),
          "scan: detects a zlib dependency (positive control)");
    check(!findings_in("#include <chrono>\n").empty(),
          "scan: detects ambient time (positive control)");
    check(!findings_in("assert(ok);\n").empty() && !findings_in("x; assert(ok);\n").empty(),
          "scan: detects a runtime assert (positive control)");
    check(findings_in("static_assert(sizeof(int) == 4);\n").empty(),
          "scan: allows static_assert (negative control)");
    check(!findings_in("std::memcpy(&f, p, 4);\n").empty(),
          "scan: detects unchecked byte copies (positive control)");
    check(
        !findings_in("#include <trading_platform/adapters/dhan_market_data_adapter.hpp>\n").empty(),
        "scan: detects another adapter (positive control)");
    check(
        !findings_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")).empty(),
        "scan: detects file I/O (positive control)");
    check(findings_in("// see \"a/b.c\"\nconst char* x = \"application/octet-stream\";\n").empty(),
          "scan: ignores comments and media types (negative control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: xts_market_data_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_inflate();
    test_prices();
    test_framing();
    test_decode();
    test_real_slices();
    test_real_flow();
    test_config();
    test_frames();
    test_emission();
    test_venue_sequence();
    test_port_rules();
    test_gaps();
    test_latches();
    test_pump();
    test_digest_and_int32();
    test_socketio_port();
    test_sink();
    test_citations();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("xts_market_data_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
