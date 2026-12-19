// SPDX-License-Identifier: GPL-3.0-or-later

#include "pacga.h"

#include <bit>
#include <cstring>
#include <initializer_list>

namespace idroid::pacga {
namespace {

// SipHash's initial state words ("somepseudorandomlygeneratedbytes").
constexpr uint64_t kInit[4] = {0x736f6d6570736575ull, 0x646f72616e646f6dull,
                               0x6c7967656e657261ull, 0x7465646279746573ull};
// The length word of a 16-byte message.
constexpr uint64_t kLength = uint64_t{16} << 56;

// ---- A64 encodings (Arm ARM, C6) ---------------------------------------------------------
constexpr uint32_t kSp = 31, kZr = 31, kLr = 30;

uint32_t add(uint32_t d, uint32_t n, uint32_t m) { return 0x8b000000u | m << 16 | n << 5 | d; }
// EOR Xd, Xn, Xm, ROR #r
uint32_t eor_ror(uint32_t d, uint32_t n, uint32_t m, uint32_t r) {
  return 0xca000000u | 3u << 22 | m << 16 | r << 10 | n << 5 | d;
}
uint32_t eor(uint32_t d, uint32_t n, uint32_t m) { return 0xca000000u | m << 16 | n << 5 | d; }
// ROR Xd, Xn, #r (EXTR Xd, Xn, Xn, #r)
uint32_t ror(uint32_t d, uint32_t n, uint32_t r) { return 0x93c00000u | n << 16 | r << 10 | n << 5 | d; }
// Logical immediates: N:immr:imms of the bitmask.
uint32_t eor_imm(uint32_t d, uint32_t n, uint32_t nrs) { return 0xd2000000u | nrs << 10 | n << 5 | d; }
uint32_t and_imm(uint32_t d, uint32_t n, uint32_t nrs) { return 0x92000000u | nrs << 10 | n << 5 | d; }
constexpr uint32_t kImm0xff = 1u << 12 | 0u << 6 | 7u;             // N=1 immr=0 imms=7
constexpr uint32_t kImmHigh32 = 1u << 12 | 32u << 6 | 31u;         // N=1 immr=32 imms=31
uint32_t movz(uint32_t d, uint32_t imm16, uint32_t hw) { return 0xd2800000u | hw << 21 | imm16 << 5 | d; }
uint32_t mov(uint32_t d, uint32_t m) { return 0xaa0003e0u | m << 16 | d; }  // ORR Xd, XZR, Xm
uint32_t adr(uint32_t d, int64_t delta) {
  const uint32_t imm = static_cast<uint32_t>(delta);
  return 0x10000000u | ((imm & 3u) << 29) | (((imm >> 2) & 0x7ffffu) << 5) | d;
}
uint32_t ldr_literal(uint32_t t, int64_t delta) {
  return 0x58000000u | (static_cast<uint32_t>(delta / 4) & 0x7ffffu) << 5 | t;
}
uint32_t ldp(uint32_t t, uint32_t t2, uint32_t n, uint32_t off) {
  return 0xa9400000u | (off / 8) << 15 | t2 << 10 | n << 5 | t;
}
uint32_t stp(uint32_t t, uint32_t t2, uint32_t n, uint32_t off) {
  return 0xa9000000u | (off / 8) << 15 | t2 << 10 | n << 5 | t;
}
uint32_t ldr(uint32_t t, uint32_t n, uint32_t off) { return 0xf9400000u | (off / 8) << 10 | n << 5 | t; }
uint32_t str(uint32_t t, uint32_t n, uint32_t off) { return 0xf9000000u | (off / 8) << 10 | n << 5 | t; }
uint32_t add_imm(uint32_t d, uint32_t n, uint32_t imm) { return 0x91000000u | imm << 10 | n << 5 | d; }
uint32_t sub_imm(uint32_t d, uint32_t n, uint32_t imm) { return 0xd1000000u | imm << 10 | n << 5 | d; }
constexpr uint32_t kRet = 0xd65f03c0u;

bool encode_branch(uint32_t op, uint64_t from, uint64_t to, uint32_t* out) {
  const int64_t delta = static_cast<int64_t>(to - from);
  if (delta & 3) return false;
  const int64_t words = delta / 4;
  if (words < -(int64_t{1} << 25) || words >= (int64_t{1} << 25)) return false;
  *out = op | (static_cast<uint32_t>(words) & 0x03ffffffu);
  return true;
}

// The registers a stub saves: the routine's x0-x7 and the link register.
constexpr uint32_t kFrame = 128 + 80;  // the red zone, then the saved registers (16-aligned)

}  // namespace

uint64_t code(const uint64_t key[2], uint64_t pointer, uint64_t modifier) {
  const uint64_t k0 = key[0], k1 = key[1];
  uint64_t v0 = kInit[0] ^ k0, v1 = kInit[1] ^ k1, v2 = kInit[2] ^ k0, v3 = kInit[3] ^ k1;
  const auto round = [&] {
    v0 += v1;
    v1 = std::rotl(v1, 13) ^ v0;
    v0 = std::rotl(v0, 32);
    v2 += v3;
    v3 = std::rotl(v3, 16) ^ v2;
    v0 += v3;
    v3 = std::rotl(v3, 21) ^ v0;
    v2 += v1;
    v1 = std::rotl(v1, 17) ^ v2;
    v2 = std::rotl(v2, 32);
  };
  for (const uint64_t word : {pointer, modifier, kLength}) {
    v3 ^= word;
    round();
    round();
    v0 ^= word;
  }
  v2 ^= 0xff;
  for (unsigned i = 0; i < 4; ++i) round();
  return (v0 ^ v1 ^ v2 ^ v3) & 0xffffffff00000000ull;
}

bool encode_b(uint64_t from, uint64_t to, uint32_t* out) { return encode_branch(0x14000000u, from, to, out); }

size_t emit_routine(uint8_t* out, const uint64_t* key) {
  const uint64_t key_at = reinterpret_cast<uint64_t>(key);
  memcpy(out, &key_at, 8);
  memcpy(out + 8, kInit, sizeof kInit);
  constexpr size_t kWords = 5 + 4 + 1 + 3 * (2 + 2 * 10) + 1 + 4 * 10 + 5;
  static_assert(kRoutineEntry + 4 * kWords <= kRoutineBytes);
  uint32_t w[kWords];
  size_t n = 0;
  const auto at = [&] { return static_cast<int64_t>(kRoutineEntry + n * 4); };
  // v0..v3 in x2..x5, the key in x6/x7, the words in x0, x1 and x6.
  // Load kInit via two LDPs while the key pointer dereference is in flight.
  w[n] = ldr_literal(6, 0 - at()), ++n;
  w[n] = adr(2, 8 - at()), ++n;
  w[n++] = ldp(4, 5, 2, 16);
  w[n++] = ldp(2, 3, 2, 0);
  w[n++] = ldp(6, 7, 6, 0);
  w[n++] = eor(2, 2, 6);
  w[n++] = eor(3, 3, 7);
  w[n++] = eor(4, 4, 6);
  w[n++] = eor(5, 5, 7);
  // Interleave the two independent SipHash-2-4 halves so wide cores dual-issue each step.
  const auto round = [&] {
    w[n++] = add(2, 2, 3);           // v0 += v1
    w[n++] = add(4, 4, 5);           // v2 += v3
    w[n++] = eor_ror(3, 2, 3, 51);   // v1 = rotl(v1, 13) ^ v0
    w[n++] = eor_ror(5, 4, 5, 48);   // v3 = rotl(v3, 16) ^ v2
    w[n++] = ror(2, 2, 32);          // v0 = rotl(v0, 32)
    w[n++] = add(4, 4, 3);           // v2 += v1 (ready before ror v0 completes)
    w[n++] = add(2, 2, 5);           // v0 += v3
    w[n++] = eor_ror(3, 4, 3, 47);   // v1 = rotl(v1, 17) ^ v2
    w[n++] = eor_ror(5, 2, 5, 43);   // v3 = rotl(v3, 21) ^ v0
    w[n++] = ror(4, 4, 32);          // v2 = rotl(v2, 32)
  };
  w[n++] = movz(6, static_cast<uint32_t>(kLength >> 48), 3);
  for (const uint32_t word : {0u, 1u, 6u}) {
    w[n++] = eor(5, 5, word);
    round();
    round();
    w[n++] = eor(2, 2, word);
  }
  w[n++] = eor_imm(4, 4, kImm0xff);
  for (unsigned i = 0; i < 4; ++i) round();
  w[n++] = eor(0, 2, 3);
  w[n++] = eor(4, 4, 5);
  w[n++] = eor(0, 0, 4);
  w[n++] = and_imm(0, 0, kImmHigh32);
  w[n++] = kRet;
  memcpy(out + kRoutineEntry, w, n * 4);
  return kRoutineEntry + n * 4;
}

size_t emit_stub(uint32_t* out, uint64_t at, uint64_t routine, uint64_t site, uint32_t insn) {
  const uint32_t rd = insn & 31, rn = (insn >> 5) & 31, rm = (insn >> 16) & 31;
  size_t n = 0;
  out[n++] = sub_imm(kSp, kSp, kFrame);
  out[n++] = stp(0, 1, kSp, 0);
  out[n++] = stp(2, 3, kSp, 16);
  out[n++] = stp(4, 5, kSp, 32);
  out[n++] = stp(6, 7, kSp, 48);
  out[n++] = str(kLr, kSp, 64);
  // Move operands (Xn -> x0, Xm|SP -> x1) directly from live registers rather than reloading
  // through the stack (avoids store-to-load forwarding stalls right after the STPs above).
  if (rn == 1 && rm == 0) {
    out[n++] = mov(2, 0);
    out[n++] = mov(0, 1);
    out[n++] = mov(1, 2);
  } else if (rm == 0) {
    out[n++] = mov(1, 0);
    if (rn == 31) out[n++] = movz(0, 0, 0);
    else if (rn != 0) out[n++] = mov(0, rn);
  } else {
    if (rn == 31) out[n++] = movz(0, 0, 0);
    else if (rn != 0) out[n++] = mov(0, rn);
    if (rm == 31) out[n++] = add_imm(1, kSp, kFrame);
    else if (rm != 1) out[n++] = mov(1, rm);
  }
  if (!encode_branch(0x94000000u, at + n * 4, routine, &out[n])) return 0;  // BL
  ++n;
  // Place result in Xd directly and skip restoring Xd from the stack so we never trigger a
  // 64-bit store -> 128-bit LDP partial store-to-load forwarding stall.
  if (rd != 0 && rd != kZr) out[n++] = mov(rd, 0);
  for (uint32_t p = 0; p < 8; p += 2) {
    if (rd == p) out[n++] = ldr(p + 1, kSp, (p + 1) * 8);
    else if (rd == p + 1) out[n++] = ldr(p, kSp, p * 8);
    else out[n++] = ldp(p, p + 1, kSp, p * 8);
  }
  if (rd != kLr) out[n++] = ldr(kLr, kSp, 64);
  out[n++] = add_imm(kSp, kSp, kFrame);
  if (!encode_b(at + n * 4, site + 4, &out[n])) return 0;
  ++n;
  return n * 4;
}

}  // namespace idroid::pacga
