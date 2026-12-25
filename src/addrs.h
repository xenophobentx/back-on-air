// addrs.h: runtime VA translation between supported Steam builds of SplitSecond.exe.
// Every address constant in the codebase is the English/German Steam build 385319 VA.
// On that build ss_addr(va) is an identity pass-through; on other supported builds
// (Russian depot 297867, Polish depot 297866) it maps the EN VA to the active build's
// VA via a sorted table (and a per-section shift for .data).
#pragma once
#include <cstddef>
#include <cstdint>

enum class SsExeBuild { kUnknown, kSteamEn, kSteamRu, kSteamPl };

void ss_addrs_set_build(SsExeBuild build);
bool ss_addrs_translated();  // true when the active build needs VA translation (non-EN)

// Optional callback invoked once per unmapped EN VA when ss_addr() misses on a translated build.
void ss_addrs_set_miss_logger(void (*fn)(uintptr_t en_va));

// True when en_va has a known mapping for the active build (always true on EN), without logging a miss.
bool ss_addr_known(uintptr_t en_va);

// Translate an English Steam build 385319 VA to the active executable's VA.
// On EN this is an identity pass-through. On a translated build (RU/PL), returns 0 and logs once
// if en_va is not mapped (or has a 0 slot in kAddrMap), so new EN-only features can opt out cleanly.
uintptr_t ss_addr(uintptr_t en_va);

// Compare a code signature from the EN build against the active executable at ss_addr(en_va) (or at an already-translated VA).
// On EN this is a straight memcmp; on translated builds, 4-byte game VAs and rel32 branch/call targets embedded
// inside the EN signature are matched against their translated addresses.
bool ss_sig_match(uintptr_t en_va, const uint8_t* en_sig, size_t len);
bool ss_sig_match_at(uintptr_t actual_va, const uint8_t* en_sig, size_t len);
