// Tutorial intro skip (skip_tutorial_intro = false | true; default false; SS_SKIP_TUTORIAL_INTRO).
//
// On the tutorial track (nem_training, global byte *(uint8_t*)0x00D69418 != 0), the unskippable intro flyover
// runs as a Cameras::cGameEventSequenceCameraMode (vtable 0x00C5ED6C, slot 4 GetNextMode at 0x00C5ED7C ->
// 0x00AB1D00, __thiscall, 1 stack arg, ret 4). Inside GetNextMode, [this+0x60] points to the active sequence
// (float duration at +0) and [this+0x58] is its elapsed time; once elapsed > duration, GetNextMode takes its native
// completion branch and hands camera/control back to the player.
//
// Wrapping .rdata slot 0x00C5ED7C via ss_write_word (zero .text bytes modified; SecuROM-safe) leaves cGameStateIntro
// untouched (so the normal-race track-name/record banner never appears on the tutorial) and expires only the opening
// tutorial intro sequence cleanly along the game's own exit path.
#include <windows.h>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "menu.h"
#include "ss_shared.h"

namespace {

constexpr uintptr_t kRenderer = 0xD64708;
constexpr uint32_t kRendererDevice = 0x578;
constexpr uintptr_t kSeqCamSlot4 = 0x00C5ED7C;  // Cameras::cGameEventSequenceCameraMode vtable 0x00C5ED6C, slot 4
constexpr uintptr_t kSeqCamOrig = 0x00AB1D00;
constexpr uint8_t kSeqCamSig[8] = {0x6A, 0xFF, 0x68, 0x19, 0x45, 0xB6, 0x00, 0x64};
constexpr uintptr_t kTutorialFlag = 0x00D69418;  // non-zero while running the tutorial track (nem_training)

using SeqCamNextFn = int(__attribute__((thiscall)) *)(uint8_t*, void*);
SeqCamNextFn g_orig_seq_next = nullptr;
volatile LONG g_enabled = 0;
volatile LONG g_hooked = 0;
volatile LONG g_started = 0;

bool Readable(uintptr_t p, size_t n) {
  MEMORY_BASIC_INFORMATION mbi;
  if (p < 0x10000 || !SS_VQ(reinterpret_cast<void*>(p), &mbi, sizeof mbi)) return false;
  if (mbi.State != MEM_COMMIT || !mbi.Protect || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return p + n <= reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
}

inline uint32_t Rd(uintptr_t va) { return *reinterpret_cast<const volatile uint32_t*>(va); }

std::string Setting(const char* env, const char* key) {
  const char* e = getenv(env);
  std::string v = e ? std::string(e) : ss_conf(key);
  for (char& c : v) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return v;
}

bool ParseBool(const std::string& v) {
  return v == "1" || v == "true" || v == "on" || v == "yes";
}

bool DeviceReady() {
  if (!Readable(kRenderer, 4)) return false;
  const uintptr_t r = Rd(kRenderer);
  return r && Readable(r + kRendererDevice, 4) && Rd(r + kRendererDevice) != 0;
}

int __attribute__((thiscall, force_align_arg_pointer)) SeqCamNextHook(uint8_t* self, void* ctx) {
  if (g_enabled != 0 && self && Readable(kTutorialFlag, 1) && *reinterpret_cast<const volatile uint8_t*>(kTutorialFlag) != 0) {
    if (Readable(reinterpret_cast<uintptr_t>(self) + 0x58, 12)) {
      const uintptr_t seq = Rd(reinterpret_cast<uintptr_t>(self) + 0x60);
      if (seq && Readable(seq, 4)) {
        float dur = 0.0f, el = 0.0f;
        memcpy(&dur, reinterpret_cast<const void*>(seq), 4);
        memcpy(&el, self + 0x58, 4);
        // Only skip at the start of the sequence (el < 1.0s) so toggling the setting mid-intro does not
        // cut the camera while the game's intro state timer is still counting down.
        if (dur >= 10.0f && el < 1.0f) {
          const float done = dur + 1.0f;
          memcpy(self + 0x58, &done, 4);
          const int ret = g_orig_seq_next(self, ctx);
          static bool has_skipped = false;
          static uintptr_t last_seq = 0;
          static DWORD last_skip_ms = 0;
          const DWORD now = GetTickCount();
          if (!has_skipped || seq != last_seq || now - last_skip_ms >= 2000) {
            has_skipped = true;
            last_seq = seq;
            last_skip_ms = now;
            ss_audio_stop_speech();
            ss_log("[tutorial] skipped tutorial intro sequence (seq=%p, dur=%.2fs) -> ret=%d",
                   reinterpret_cast<void*>(seq), dur, ret);
          }
          return ret;
        }
      }
    }
  }
  return g_orig_seq_next(self, ctx);
}

DWORD WINAPI Worker(LPVOID) {
  const DWORD t0 = GetTickCount();
  while (!DeviceReady()) {
    if (GetTickCount() - t0 > 300000) return 0;
    Sleep(100);
  }
  for (int i = 0; i < 600; ++i) {
    if (Readable(kSeqCamSlot4, 4) && Rd(kSeqCamSlot4) == kSeqCamOrig &&
        Readable(kSeqCamOrig, sizeof kSeqCamSig) &&
        memcmp(reinterpret_cast<const void*>(kSeqCamOrig), kSeqCamSig, sizeof kSeqCamSig) == 0) {
      g_orig_seq_next = reinterpret_cast<SeqCamNextFn>(kSeqCamOrig);
      if (ss_write_word(reinterpret_cast<void*>(kSeqCamSlot4), reinterpret_cast<uintptr_t>(&SeqCamNextHook))) {
        InterlockedExchange(&g_hooked, 1);
        ss_log("[tutorial] skip_tutorial_intro %s: cGameEventSequenceCameraMode::GetNextMode (0x%08X, slot 0x%08X) wrapped",
               g_enabled ? "on" : "off", static_cast<unsigned>(kSeqCamOrig), static_cast<unsigned>(kSeqCamSlot4));
      } else {
        ss_log("[tutorial] could not write slot 0x%08X; tutorial intro left to the game",
               static_cast<unsigned>(kSeqCamSlot4));
      }
      return 0;
    }
    Sleep(100);
  }
  ss_log("[tutorial] cGameEventSequenceCameraMode slot 0x%08X did not match the known build; tutorial intro left to the game",
         static_cast<unsigned>(kSeqCamSlot4));
  return 0;
}

bool Apply(const char* key, const char* value) {
  if (strcmp(key, "skip_tutorial_intro") || !g_hooked) return false;
  const bool on = ParseBool(value ? value : "");
  InterlockedExchange(&g_enabled, on ? 1 : 0);
  ss_log("[tutorial] from the settings menu: skip_tutorial_intro %s", on ? "on" : "off");
  return true;
}

MenuRegistrar g_row(MenuChoiceRow("skip_tutorial_intro", "SKIP TUTORIAL INTRO", MENU_PAGE_GAME, MENU_LIVE, "false",
                                  {{"false", "OFF"}, {"true", "ON"}}, Apply));

}  // namespace

void ss_tutorial_start() {
  if (InterlockedExchange(&g_started, 1)) return;
  if (!ss_conf_present() && !getenv("SS_SKIP_TUTORIAL_INTRO")) return;
  if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
    ss_log("[tutorial] unexpected image base; tutorial intro left to the game");
    return;
  }
  const bool enabled = ParseBool(Setting("SS_SKIP_TUTORIAL_INTRO", "skip_tutorial_intro"));
  InterlockedExchange(&g_enabled, enabled ? 1 : 0);
  if (!enabled && !ss_menu_wanted()) return;
  if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(t);
}
