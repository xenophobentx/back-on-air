// Unit tests for src/cartex_core.h.
#include <cstdio>
#include "../src/cartex_core.h"

namespace {

int g_fail = 0;
void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fail;
  }
}

}  // namespace

int main() {
  using cartex::Mode;

  Check(cartex::ParseMode(nullptr) == Mode::kOff, "null -> kOff");
  Check(cartex::ParseMode("") == Mode::kOff, "empty -> kOff");
  Check(cartex::ParseMode("game") == Mode::kOff, "game -> kOff");
  Check(cartex::ParseMode("off") == Mode::kOff, "off -> kOff");
  Check(cartex::ParseMode("dxt1") == Mode::kOff, "dxt1 -> kOff");
  Check(cartex::ParseMode("uncompressed") == Mode::kUncompressed, "uncompressed -> kUncompressed");
  Check(cartex::ParseMode("high") == Mode::kUncompressed, "high -> kUncompressed");
  Check(cartex::ParseMode("on") == Mode::kUncompressed, "on -> kUncompressed");
  Check(cartex::ParseMode("ultra") == Mode::kInvalid, "ultra -> kInvalid");

  Check(cartex::IsCompositeDxtSize(1024, 2048), "1024x2048 player DXT1");
  Check(cartex::IsCompositeDxtSize(1024, 1024), "1024x1024 AI/split DXT1");
  Check(!cartex::IsCompositeDxtSize(512, 512), "512x512 excluded");
  Check(!cartex::IsCompositeDxtSize(2048, 2048), "2048x2048 excluded");

  Check(cartex::IsCompositorRtSize(1024, 2048), "1024x2048 compositor RT");
  Check(!cartex::IsCompositorRtSize(512, 1024), "mip 1 excluded");
  Check(!cartex::IsCompositorRtSize(1024, 1024), "1024x1024 RT excluded");

  if (g_fail) return 1;
  std::printf("cartextest: all checks passed\n");
  return 0;
}
