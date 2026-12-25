// addrs.cpp: EN (Steam build 385319) -> RU (depot 297867) / PL (depot 297866) VA translation table.
// Generated and verified from the untouched Steam SplitSecond.exe binaries.
#include "addrs.h"
#include <algorithm>
#include <cstring>
#include <mutex>

namespace {

SsExeBuild g_build = SsExeBuild::kSteamEn;
std::mutex g_miss_mu;
void (*g_miss_logger)(uintptr_t en_va) = nullptr;
uintptr_t g_missed[32] = {};
size_t g_missed_n = 0;

void LogMissOnce(uintptr_t en_va) {
  void (*logger)(uintptr_t) = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_miss_mu);
    if (!g_miss_logger) return;
    for (size_t i = 0; i < g_missed_n; ++i)
      if (g_missed[i] == en_va) return;
    if (g_missed_n >= sizeof(g_missed) / sizeof(g_missed[0])) return;
    g_missed[g_missed_n++] = en_va;
    logger = g_miss_logger;
  }
  logger(en_va);
}

struct AddrRow {
  uint32_t en;
  uint32_t ru;
  uint32_t pl;
};

// Sorted by EN VA. Every .data/.bss VA in [0xCF5000, 0xDA0000) shifts by +0x1000 on RU and +0x0 on PL.
constexpr AddrRow kAddrMap[] = {
    {0x00401000, 0x00401000, 0x00401000},  // display.cpp:281
    {0x0040D2D8, 0x0040D298, 0x0040D2B8},  // keyrepeat.cpp:91
    {0x0040E510, 0x0040E4D0, 0x0040E4F0},  // pad.cpp:497
    {0x0040EE10, 0x0040EDD0, 0x0040EDF0},  // pad.cpp:497
    {0x0040EEB3, 0x0040EE73, 0x0040EE93},  // keyrepeat.cpp:91
    {0x0040F0F0, 0x0040F0B0, 0x0040F0D0},  // pad.cpp:497
    {0x00410380, 0x00410340, 0x00410360},  // patch.cpp:282
    {0x00411A30, 0x004119F0, 0x00411A20},  // patch.cpp:262
    {0x00413530, 0x00413490, 0x00413520},  // patch.cpp:271
    {0x00413B00, 0x00413A70, 0x00413B00},  // patch.cpp:263
    {0x00413E10, 0x00413D80, 0x00413E10},  // patch.cpp:263
    {0x00414D00, 0x00414C70, 0x00414D00},  // patch.cpp:264
    {0x00414EB0, 0x00414E20, 0x00414EB0},  // patch.cpp:264
    {0x004151F0, 0x00415170, 0x004151F0},  // patch.cpp:265
    {0x004152D0, 0x00415250, 0x004152D0},  // patch.cpp:265
    {0x00417310, 0x00417280, 0x00417330},  // patch.cpp:266
    {0x00417640, 0x004175B0, 0x00417660},  // patch.cpp:266
    {0x00417940, 0x00417880, 0x00417930},  // patch.cpp:267
    {0x004179B2, 0x004178F2, 0x004179A2},  // patch.cpp:1283
    {0x00417E70, 0x00417DB0, 0x00417E60},  // patch.cpp:267
    {0x00418BF0, 0x00418B30, 0x00418BB0},  // patch.cpp:268
    {0x00419000, 0x00418F60, 0x00418FC0},  // patch.cpp:269
    {0x004194A0, 0x00419400, 0x00419460},  // patch.cpp:269
    {0x00425F30, 0x00426270, 0x00425EF0},  // boot.cpp:56
    {0x00436D60, 0x00437070, 0x00436D10},  // autopilot.cpp:83
    {0x0044DAF0, 0x0044DDD0, 0x0044DAA0},  // boot.cpp:55
    {0x0044DBC0, 0x0044DEA0, 0x0044DB70},  // boot.cpp:57
    {0x0044DDA0, 0x0044E080, 0x0044DD50},  // boot.cpp:54
    {0x00457400, 0x00457870, 0x004573B0},  // boot.cpp:55
    {0x00471240, 0x004716C0, 0x004711C0},  // options_entry.cpp:47
    {0x004713E0, 0x00471860, 0x00471360},  // options_entry.cpp:48
    {0x004714D0, 0x00471950, 0x00471450},  // options_entry.cpp:48
    {0x004715D0, 0x00471A50, 0x00471550},  // options_entry.cpp:45
    {0x004751E0, 0x004755D0, 0x00475170},  // overlay.cpp:325
    {0x00479680, 0x00479B10, 0x00479610},  // overlay.cpp:385
    {0x0047E770, 0x0047EBE0, 0x0047E6E0},  // online_login.cpp:62
    {0x0047F460, 0x0047F8D0, 0x0047F3D0},  // online_login.cpp:61
    {0x00485190, 0x004855B0, 0x00485100},  // overlay.cpp:326
    {0x0049A7A0, 0x0049ABB0, 0x0049A730},  // picture.cpp:49
    {0x0049B490, 0x0049B8C0, 0x0049B420},  // picture.cpp:48
    {0x004AF810, 0x004AFC90, 0x004AF7A0},  // patch.cpp:1447
    {0x004AF8ED, 0x004AFD6D, 0x004AF87D},  // patch.cpp:1445
    {0x004B1CE1, 0x004B2151, 0x004B1C71},  // lodfade.cpp:1027
    {0x004B2700, 0x004B2B70, 0x004B2690},  // patch.cpp:1445
    {0x004B2D85, 0x004B31F5, 0x004B2D15},  // patch.cpp:1796
    {0x004B2DA3, 0x004B3213, 0x004B2D33},  // patch.cpp:1810
    {0x004B2E24, 0x004B3294, 0x004B2DB4},  // patch.cpp:1455
    {0x004B2EBA, 0x004B332A, 0x004B2E4A},  // patch.cpp:1455
    {0x004B318C, 0x004B35FC, 0x004B311C},  // patch.cpp:1796
    {0x004B31B5, 0x004B3625, 0x004B3145},  // patch.cpp:1810
    {0x004B31C4, 0x004B3634, 0x004B3154},  // patch.cpp:1458
    {0x004B324A, 0x004B36BA, 0x004B31DA},  // patch.cpp:1924
    {0x004B3264, 0x004B36D4, 0x004B31F4},  // patch.cpp:1924
    {0x004B350B, 0x004B397B, 0x004B349B},  // patch.cpp:1925
    {0x004B3535, 0x004B39A5, 0x004B34C5},  // patch.cpp:1925
    {0x004B4FE7, 0x004B5457, 0x004B4F77},  // patch.cpp:1274
    {0x004B5065, 0x004B54D5, 0x004B4FF5},  // patch.cpp:1446
    {0x004B636C, 0x004B67DC, 0x004B62FC},  // lodfade.cpp:129
    {0x004B7CB9, 0x004B8129, 0x004B7C49},  // lodfade.cpp:137
    {0x004B8EF8, 0x004B9368, 0x004B8E88},  // aspect.cpp:312
    {0x004BD346, 0x004BD7C6, 0x004BD2F6},  // autopilot.cpp:42
    {0x004C2490, 0x004C2910, 0x004C2440},  // patch.cpp:1719
    {0x004C7CD9, 0x004C8159, 0x004C7C89},  // ppicon.cpp:76
    {0x004C9E18, 0x004CA298, 0x004C9DC8},  // ppicon.cpp:77
    {0x004C9E34, 0x004CA2B4, 0x004C9DE4},  // ppicon.cpp:77
    {0x004CCFA0, 0x004CD440, 0x004CCF50},  // patch.cpp:1719
    {0x004D6124, 0x004D6674, 0x004D60D4},  // glyphs.cpp:308
    {0x004D6166, 0x004D66B6, 0x004D6116},  // glyphs.cpp:309
    {0x004D6367, 0x004D68B7, 0x004D6317},  // keyrepeat.cpp:91
    {0x004D6406, 0x004D6956, 0x004D63B6},  // keyrepeat.cpp:91
    {0x0050AB33, 0x0050B0D3, 0x0050AAF3},  // postfx.cpp:1099
    {0x0050C0D0, 0x0050C670, 0x0050C090},  // aspect.cpp:99
    {0x0050C0E4, 0x0050C684, 0x0050C0A4},  // postfx.cpp:1100
    {0x0050C21E, 0x0050C7BE, 0x0050C1DE},  // postfx.cpp:1099
    {0x0050C250, 0x0050C7F0, 0x0050C210},  // aspect.cpp:100
    {0x0050CF60, 0x0050D500, 0x0050CF20},  // patch.cpp:281
    {0x00511410, 0x005931B0, 0x005113D0},  // audio.cpp:1926
    {0x0051A550, 0x0051AA50, 0x0051A500},  // patch.cpp:493
    {0x0051A8B0, 0x0051ADB0, 0x0051A860},  // patch.cpp:287
    {0x00530290, 0x00530690, 0x00530250},  // patch.cpp:295
    {0x005302D0, 0x005306D0, 0x00530290},  // patch.cpp:295
    {0x00534630, 0x00534A60, 0x00534600},  // postfx.cpp:88
    {0x00535080, 0x005355B0, 0x00535050},  // postfx.cpp:86
    {0x00558880, 0x00558CB0, 0x00558850},  // patch.cpp:272
    {0x0057DBE0, 0x0057E020, 0x0057DBD0},  // patch.cpp:1858
    {0x00581DE0, 0x00582200, 0x00581DD0},  // patch.cpp:1858
    {0x00581F40, 0x00582370, 0x00581F30},  // patch.cpp:1858
    {0x00582200, 0x00582630, 0x005821F0},  // patch.cpp:1808
    {0x00582E60, 0x00583290, 0x00582E50},  // patch.cpp:1858
    {0x005A2710, 0x005A2720, 0x005A26F0},  // online_login.cpp
    {0x00756694, 0x007569A4, 0x00756654},  // patch.cpp:295
    {0x007566F7, 0x00756A07, 0x007566B7},  // patch.cpp:295
    {0x007845E0, 0x007845A0, 0x00784600},  // options_entry.cpp:52
    {0x0078B292, 0x0078B332, 0x0078B2A2},  // lodfade.cpp:142
    {0x00790B90, 0x00790BC0, 0x00790BA0},  // options_entry.cpp:53
    {0x00794370, 0x00794420, 0x00794380},  // aspect.cpp:311
    {0x00794B60, 0x00794C10, 0x00794B70},  // aspect.cpp:312
    {0x007AE4B6, 0x007AE556, 0x007AE4C6},  // lodfade.cpp:1028
    {0x007BD820, 0x007BBF80, 0x007BD840},  // patch.cpp:1456
    {0x007BDBC0, 0x007BC320, 0x007BDBE0},  // patch.cpp:1457
    {0x007BDD90, 0x007BC4F0, 0x007BDDB0},  // patch.cpp:1457
    {0x007BDEA0, 0x007BC600, 0x007BDEC0},  // patch.cpp:1456
    {0x007C1B62, 0x007C02C2, 0x007C1B82},  // lodfade.cpp:127
    {0x007C1BB8, 0x007C0318, 0x007C1BD8},  // lodfade.cpp:1151
    {0x007C1BE7, 0x007C0347, 0x007C1C07},  // lodfade.cpp:146
    {0x007C1C53, 0x007C03B3, 0x007C1C73},  // lodfade.cpp:143
    {0x007C1D48, 0x007C04A8, 0x007C1D68},  // lodfade.cpp:144
    {0x007C3746, 0x007C1EA6, 0x007C3766},  // lodfade.cpp:1152
    {0x007C37D0, 0x007C1F30, 0x007C37F0},  // lodfade.cpp:1150
    {0x007C654F, 0x007C4CAF, 0x007C656F},  // streampool.cpp:136
    {0x007C8D53, 0x007C74B3, 0x007C8D73},  // patch.cpp:1461
    {0x007C9760, 0x007C7EC0, 0x007C9780},  // patch.cpp:1460
    {0x007C9B40, 0x007C82A0, 0x007C9B60},  // patch.cpp:296
    {0x007C9B60, 0x007C82C0, 0x007C9B80},  // patch.cpp:296
    {0x007CCB20, 0x007CB280, 0x007CCB40},  // patch.cpp:1460
    {0x007CCDC0, 0x007CB520, 0x007CCDE0},  // patch.cpp:1458
    {0x007CCF0F, 0x007CB66F, 0x007CCF2F},  // patch.cpp:1459
    {0x007CD02D, 0x007CB78D, 0x007CD04D},  // patch.cpp:1459
    {0x007CE453, 0x007CCBB3, 0x007CE473},  // lodfade.cpp:1154
    {0x007D8120, 0x008BCD10, 0x007D80C0},  // patch.cpp:262
    {0x0081376B, 0x00813ECB, 0x0081371B},  // lodfade.cpp:133
    {0x008138B7, 0x00814017, 0x00813867},  // lodfade.cpp:134
    {0x00813E98, 0x00814658, 0x00813E48},  // lodfade.cpp:138
    {0x008152B0, 0x00815A70, 0x00815260},  // lodfade.cpp:1153
    {0x00815562, 0x00815D22, 0x00815512},  // lodfade.cpp:136
    {0x00818510, 0x00818C60, 0x008184C0},  // quality.cpp:645
    {0x008191CE, 0x00819A1E, 0x0081917E},  // lodfade.cpp:1026
    {0x00819300, 0x00819B50, 0x008192B0},  // lodfade.cpp:1023
    {0x0081930C, 0x00819B5C, 0x008192BC},  // lodfade.cpp:1020
    {0x0081A43E, 0x0081AC2E, 0x0081A3EE},  // lodfade.cpp:1024
    {0x0081A443, 0x0081AC33, 0x0081A3F3},  // lodfade.cpp:1020
    {0x0081A4A9, 0x0081AC99, 0x0081A459},  // lodfade.cpp:1025
    {0x0081A4AE, 0x0081AC9E, 0x0081A45E},  // lodfade.cpp:1020
    {0x0082DB82, 0x0082E1B2, 0x0082DB32},  // lodfade.cpp:124
    {0x0082EB36, 0x0082F176, 0x0082EAE6},  // lodfade.cpp:128
    {0x0082EB96, 0x0082F1D6, 0x0082EB46},  // lodfade.cpp:145
    {0x00832300, 0x008328E0, 0x008322B0},  // lodfade.cpp:1161
    {0x00832361, 0x00832941, 0x00832311},  // lodfade.cpp:1162
    {0x00832378, 0x00832958, 0x00832328},  // lodfade.cpp:1163
    {0x008323A8, 0x00832988, 0x00832358},  // lodfade.cpp:126
    {0x008323C6, 0x008329A6, 0x00832376},  // lodfade.cpp:1164
    {0x008323CB, 0x008329AB, 0x0083237B},  // lodfade.cpp:1147
    {0x008326B5, 0x00832C95, 0x00832665},  // lodfade.cpp:125
    {0x00832850, 0x00832E30, 0x00832800},  // lodfade.cpp:1155
    {0x00832880, 0x00832E60, 0x00832830},  // lodfade.cpp:1156
    {0x00832885, 0x00832E65, 0x00832835},  // lodfade.cpp:1147
    {0x008328E7, 0x00832EC7, 0x00832897},  // lodfade.cpp:1157
    {0x00832902, 0x00832EE2, 0x008328B2},  // lodfade.cpp:1158
    {0x00832907, 0x00832EE7, 0x008328B7},  // lodfade.cpp:1147
    {0x008329E7, 0x00832FC7, 0x00832997},  // lodfade.cpp:1159
    {0x00832A11, 0x00832FF1, 0x008329C1},  // lodfade.cpp:1160
    {0x00832A16, 0x00832FF6, 0x008329C6},  // lodfade.cpp:1147
    {0x00844788, 0x00844D28, 0x00844738},  // lodfade.cpp:135
    {0x0085C163, 0x0085C723, 0x0085C113},  // audio.cpp:1924
    {0x00894D40, 0x00895510, 0x00894D10},  // quality.cpp:442
    {0x008950C0, 0x00895890, 0x00895090},  // quality.cpp:442
    {0x00898330, 0x00898B10, 0x00898300},  // quality.cpp:442
    {0x008985B6, 0x00898D96, 0x00898586},  // lodfade.cpp:147
    {0x00898BB0, 0x00899390, 0x00898B80},  // quality.cpp:443
    {0x00898D70, 0x00899550, 0x00898D40},  // quality.cpp:443
    {0x00899970, 0x0089A120, 0x00899940},  // quality.cpp:443
    {0x008A5470, 0x008A5CF0, 0x008A5440},  // audio.cpp:636
    {0x008A5B40, 0x008A63C0, 0x008A5B10},  // audio.cpp:1509
    {0x008A6260, 0x008A6AE0, 0x008A6230},  // audio.cpp:2287
    {0x008A6310, 0x008A6B90, 0x008A62E0},  // audio.cpp:2287
    {0x008A63F0, 0x008A6C70, 0x008A63C0},  // audio.cpp:1922
    {0x008A6F20, 0x008A77A0, 0x008A6EF0},  // audio.cpp:1921
    {0x008A7700, 0x008A7F80, 0x008A76D0},  // audio.cpp:1923
    {0x009823F0, 0x00982B50, 0x009823E0},  // aspect.cpp:731
    {0x00982410, 0x00982B70, 0x00982400},  // aspect.cpp:731
    {0x00987E60, 0x00988680, 0x00987EC0},  // aspect.cpp:109
    {0x0098A970, 0x0098B190, 0x0098A9D0},  // glyphs.cpp:147
    {0x0098CDF0, 0x0098D610, 0x0098CE50},  // aspect.cpp:107
    {0x0098D2E0, 0x0098DB00, 0x0098D340},  // glyphs.cpp:123
    {0x00991010, 0x00991830, 0x00991070},  // glyphs.cpp:147
    {0x00A151D0, 0x00A15830, 0x00A151A0},  // glyphs.cpp:347
    {0x00A15BB0, 0x00A16210, 0x00A15B80},  // glyphs.cpp:346
    {0x00A15C3D, 0x00A1629D, 0x00A15C0D},  // glyphs.cpp:348
    {0x00A18700, 0x00A18DC0, 0x00A186E0},  // kbhook.cpp:49
    {0x00A1FC00, 0x00A20240, 0x00A1FBE0},  // patch.cpp:1808
    {0x00A25A20, 0x00A26040, 0x00A25A00},  // online_login.cpp:59
    {0x00A286E0, 0x00A28CF0, 0x00A286C0},  // online_login.cpp:58
    {0x00A356A0, 0x00A35CF0, 0x00A35680},  // lodfade.cpp:1021
    {0x00A35815, 0x00A35E65, 0x00A357F5},  // lodfade.cpp:1021
    {0x00ABEF9E, 0x00ABF3DE, 0x00ABEF7E},  // streampool.cpp:136
    {0x00B6B2F4, 0x00B6B6A4, 0x00B6B2E4},  // quality.cpp:446
    {0x00B6C1C0, 0x00B6C570, 0x00B6C1B0},  // picture.cpp:54
    {0x00B7F212, 0x00B7F5C2, 0x00B7F202},  // quality.cpp:395
    {0x00B7F2B2, 0x00B7F662, 0x00B7F2A2},  // quality.cpp:396
    {0x00B807B4, 0x00B80B64, 0x00B807A4},  // quality.cpp:403
    {0x00B807D4, 0x00B80B84, 0x00B807C4},  // quality.cpp:404
    {0x00B80832, 0x00B80BE2, 0x00B80822},  // quality.cpp:405
    {0x00B80862, 0x00B80C12, 0x00B80852},  // quality.cpp:413
    {0x00B80982, 0x00B80D32, 0x00B80972},  // quality.cpp:414
    {0x00B80A24, 0x00B80DD4, 0x00B80A14},  // quality.cpp:406
    {0x00B80AB0, 0x00B80E60, 0x00B80AA0},  // picture.cpp:54
    {0x00B81330, 0x00B816E0, 0x00B81320},  // quality.cpp:376
    {0x00B81562, 0x00B81912, 0x00B81552},  // quality.cpp:366
    {0x00B815C2, 0x00B81972, 0x00B815B2},  // quality.cpp:366
    {0x00B815F6, 0x00B819A6, 0x00B815E6},  // quality.cpp:367
    {0x00B81626, 0x00B819D6, 0x00B81616},  // quality.cpp:367
    {0x00B81652, 0x00B81A02, 0x00B81642},  // quality.cpp:368
    {0x00B816B2, 0x00B81A62, 0x00B816A2},  // quality.cpp:368
    {0x00B816E6, 0x00B81A96, 0x00B816D6},  // quality.cpp:369
    {0x00B81716, 0x00B81AC6, 0x00B81706},  // quality.cpp:369
    {0x00B836A0, 0x00B83A50, 0x00B83690},  // quality.cpp:653
    {0x00B83A76, 0x00B83E26, 0x00B83A66},  // quality.cpp:646
    {0x00B84160, 0x00B84510, 0x00B84150},  // picture.cpp:54
    {0x00B937E0, 0x00B93B90, 0x00B937D0},  // quality.cpp:387
    {0x00B9B000, 0x00B9C000, 0x00B9B000},  // display.cpp:281
    {0x00B9B100, 0x00B9C100, 0x00B9B100},  // overlay.cpp:66
    {0x00B9B120, 0x00B9C120, 0x00B9B120},  // patch.cpp:891
    {0x00B9B1A8, 0x00B9C1A8, 0x00B9B1A8},  // overlay.cpp:65
    {0x00B9B1F0, 0x00B9C1F0, 0x00B9B1F0},  // overlay.cpp:67
    {0x00B9B214, 0x00B9C214, 0x00B9B214},  // overlay.cpp:68
    {0x00B9B2A8, 0x00B9C2A8, 0x00B9B2A8},  // menu.cpp:1616
    {0x00B9B2B8, 0x00B9C2B8, 0x00B9B2B8},  // kbhook.cpp:47
    {0x00B9B2CC, 0x00B9C2CC, 0x00B9B2CC},  // patch.cpp:924
    {0x00B9B348, 0x00B9C348, 0x00B9B348},  // tunnel.cpp:50
    {0x00B9B350, 0x00B9C350, 0x00B9B350},  // tunnel.cpp:50
    {0x00B9B354, 0x00B9C354, 0x00B9B354},  // tunnel.cpp:50
    {0x00B9B358, 0x00B9C358, 0x00B9B358},  // tunnel.cpp:51
    {0x00B9B35C, 0x00B9C35C, 0x00B9B35C},  // tunnel.cpp:51
    {0x00B9B368, 0x00B9C368, 0x00B9B368},  // tunnel.cpp:51
    {0x00B9B3C4, 0x00B9C3C4, 0x00B9B3C4},  // slipstream.cpp:63
    {0x00B9B3F8, 0x00B9C3F8, 0x00B9B3F8},  // audio.cpp:1972
    {0x00B9B424, 0x00B9C424, 0x00B9B424},  // audio.cpp:1972
    {0x00B9B434, 0x00B9C434, 0x00B9B434},  // audio.cpp:1972
    {0x00B9B43C, 0x00B9C43C, 0x00B9B43C},  // audio.cpp:2154
    {0x00B9B56C, 0x00B9C56C, 0x00B9B56C},  // tunnel.cpp:624
    {0x00BA0C14, 0x00BA1C14, 0x00BA0C14},  // patch.cpp:279
    {0x00BA1DB0, 0x00BA2DBC, 0x00BA1DB0},  // glyphs.cpp:424
    {0x00BA1FE0, 0x00BA2FEC, 0x00BA1FE0},  // glyphs.cpp:425
    {0x00BA2904, 0x00BA3914, 0x00BA2904},  // pad.cpp:496
    {0x00BA2AA4, 0x00BA3AB4, 0x00BA2AA4},  // patch.cpp:262
    {0x00BA3110, 0x00BA4120, 0x00BA3110},  // patch.cpp:263
    {0x00BA32DC, 0x00BA42EC, 0x00BA32DC},  // patch.cpp:264
    {0x00BA3398, 0x00BA43A8, 0x00BA3398},  // patch.cpp:265
    {0x00BA3518, 0x00BA4528, 0x00BA3518},  // patch.cpp:266
    {0x00BA36A4, 0x00BA46B4, 0x00BA36A4},  // patch.cpp:267
    {0x00BA3894, 0x00BA48A4, 0x00BA3894},  // patch.cpp:268
    {0x00BA38C0, 0x00BA48D0, 0x00BA38C0},  // patch.cpp:269
    {0x00BA795C, 0x00BA8974, 0x00BA795C},  // autopilot.cpp:83
    {0x00BA796C, 0x00BA8984, 0x00BA796C},  // autopilot.cpp:83
    {0x00BAA2FC, 0x00BAB314, 0x00BAA2FC},  // boot.cpp:52
    {0x00BAA370, 0x00BAB388, 0x00BAA370},  // options_entry.cpp:54
    {0x00BAA9DC, 0x00BAB9F4, 0x00BAA9DC},  // aspect.cpp:102
    {0x00BAE914, 0x00BAF92C, 0x00BAE914},  // options_entry.cpp:43
    {0x00BB0F58, 0x00BB1F70, 0x00BB0F58},  // online_login.cpp:60
    {0x00BB4048, 0x00BB5060, 0x00BB4048},  // picture.cpp:49
    {0x00BB42B0, 0x00BB52C8, 0x00BB42B0},  // picture.cpp:48
    {0x00BB642C, 0x00BB7444, 0x00BB642C},  // extras.cpp:62
    {0x00BB7C18, 0x00BB8C30, 0x00BB7C18},  // autopilot.cpp:44
    {0x00BB7EDC, 0x00BB8EF4, 0x00BB7EDC},  // patch.cpp:1719
    {0x00BB8494, 0x00BB94AC, 0x00BB8494},  // ppicon.cpp:43
    {0x00BB87F4, 0x00BB980C, 0x00BB87F4},  // ppicon.cpp:38
    {0x00BB87F8, 0x00BB9810, 0x00BB87F8},  // ppicon.cpp:41
    {0x00BB8D38, 0x00BB9D50, 0x00BB8D38},  // patch.cpp:1719
    {0x00BBABC8, 0x00BBBBE0, 0x00BBABC8},  // glyphs.cpp:136
    {0x00BBABF8, 0x00BBBC10, 0x00BBABF8},  // glyphs.cpp:135
    {0x00BBAC24, 0x00BBBC3C, 0x00BBAC24},  // glyphs.cpp:134
    {0x00BBAC50, 0x00BBBC68, 0x00BBAC50},  // glyphs.cpp:133
    {0x00BBAC7C, 0x00BBBC94, 0x00BBAC7C},  // glyphs.cpp:132
    {0x00BBACA8, 0x00BBBCC0, 0x00BBACA8},  // glyphs.cpp:124
    {0x00BC0A84, 0x00BC1AEC, 0x00BC0A84},  // autopilot.cpp:46
    {0x00BC0BB4, 0x00BC1C1C, 0x00BC0BB4},  // patch.cpp:285
    {0x00BC93DC, 0x00BCA42C, 0x00BC93DC},  // postfx.cpp:84
    {0x00BD1268, 0x00BD22B8, 0x00BD1268},  // aspect.cpp:774
    {0x00BD12B0, 0x00BD2300, 0x00BD12B0},  // aspect.cpp:775
    {0x00BD12F8, 0x00BD2348, 0x00BD12F8},  // aspect.cpp:776
    {0x00BD27AC, 0x00BD37FC, 0x00BD27AC},  // glyphs.cpp:145
    {0x00BD3F70, 0x00BD4FC0, 0x00BD3F70},  // patch.cpp:1726
    {0x00BD4238, 0x00BD5288, 0x00BD4238},  // patch.cpp:1727
    {0x00BD44EC, 0x00BD553C, 0x00BD44EC},  // patch.cpp:1728
    {0x00BD4714, 0x00BD5764, 0x00BD4714},  // patch.cpp:1729
    {0x00C12178, 0x00C131C8, 0x00C12178},  // aspect.cpp:777
    {0x00C199DC, 0x00C1AA2C, 0x00C199DC},  // patch.cpp:294
    {0x00C314DC, 0x00C32534, 0x00C314DC},  // quality.cpp:819
    {0x00C314EC, 0x00C32544, 0x00C314EC},  // quality.cpp:442
    {0x00C314F4, 0x00C3254C, 0x00C314F4},  // quality.cpp:442
    {0x00C314FC, 0x00C32554, 0x00C314FC},  // quality.cpp:442
    {0x00C31944, 0x00C3299C, 0x00C31944},  // quality.cpp:819
    {0x00C31954, 0x00C329AC, 0x00C31954},  // quality.cpp:443
    {0x00C3195C, 0x00C329B4, 0x00C3195C},  // quality.cpp:443
    {0x00C31964, 0x00C329BC, 0x00C31964},  // quality.cpp:443
    {0x00C3276C, 0x00BA2C5C, 0x00C3276C},  // ppicon.cpp:42
    {0x00C32848, 0x00C3389C, 0x00C32848},  // audio.cpp:1508
    {0x00C32A2C, 0x00C33A80, 0x00C32A2C},  // audio.cpp:1920
    {0x00C3D5CC, 0x00C3E61C, 0x00C3D5CC},  // aspect.cpp:112
    {0x00C41CF4, 0x00C42D44, 0x00C41CF4},  // aspect.cpp:105
    {0x00C41D3C, 0x00C42D8C, 0x00C41D3C},  // glyphs.cpp:122
    {0x00C4AAC4, 0x00C4BB0C, 0x00C4AAC4},  // extras.cpp:56
    {0x00C4BD24, 0x00C4CD6C, 0x00C4BD24},  // online.cpp:40
    {0x00C5C124, 0x00C5D16C, 0x00C5C124},  // patch.cpp:2285
    {0x0118E000, 0x0118F000, 0x0118E000},  // kImageSectionsEnd (.rsrc end / .bind start)
};
constexpr size_t kAddrMapCount = sizeof(kAddrMap) / sizeof(kAddrMap[0]);

bool LookupActive(uintptr_t en_va, uintptr_t* out) {
  if (g_build == SsExeBuild::kSteamEn) {
    *out = en_va;
    return true;
  }
  if (g_build != SsExeBuild::kSteamRu && g_build != SsExeBuild::kSteamPl) return false;

  if (en_va >= 0x00CF5000u && en_va < 0x00DA0000u) {
    *out = g_build == SsExeBuild::kSteamRu ? en_va + 0x1000u : en_va;
    return true;
  }
  const uint32_t key = static_cast<uint32_t>(en_va);
  const AddrRow* end = kAddrMap + kAddrMapCount;
  const AddrRow* it = std::lower_bound(kAddrMap, end, key,
                                       [](const AddrRow& a, uint32_t k) { return a.en < k; });
  if (it != end && it->en == key) {
    const uint32_t mapped = g_build == SsExeBuild::kSteamRu ? it->ru : it->pl;
    if (mapped == 0) return false;
    *out = mapped;
    return true;
  }
  return false;
}

uint32_t ReadU32(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return v;
}

}  // namespace

void ss_addrs_set_build(SsExeBuild build) {
  std::lock_guard<std::mutex> lock(g_miss_mu);
  g_build = build;
  g_missed_n = 0;
}
bool ss_addrs_translated() { return g_build != SsExeBuild::kSteamEn && g_build != SsExeBuild::kUnknown; }
void ss_addrs_set_miss_logger(void (*fn)(uintptr_t en_va)) {
  std::lock_guard<std::mutex> lock(g_miss_mu);
  g_miss_logger = fn;
  g_missed_n = 0;
}

bool ss_addr_known(uintptr_t en_va) {
  uintptr_t mapped = 0;
  return LookupActive(en_va, &mapped);
}

uintptr_t ss_addr(uintptr_t en_va) {
  uintptr_t mapped = 0;
  if (LookupActive(en_va, &mapped)) return mapped;
  if (ss_addrs_translated()) LogMissOnce(en_va);
  return 0;
}

bool ss_sig_match_at(uintptr_t actual_va, const uint8_t* en_sig, size_t len) {
  if (!actual_va || !en_sig) return false;
  const auto* actual = reinterpret_cast<const uint8_t*>(actual_va);
  if (!ss_addrs_translated()) return std::memcmp(actual, en_sig, len) == 0;

  size_t i = 0;
  while (i < len) {
    // 1. Embedded 32-bit game VA (0x00401000..0x00DA0000) that shifted between builds.
    //    If w_actual == w_en, treat it as literal instruction bytes (e.g. "8D BE D8 00" = 0x00D8BE8D)
    //    rather than forcing a .data shift on an opcode + displacement.
    if (i + 4 <= len) {
      const uint32_t w_en = ReadU32(en_sig + i);
      const uint32_t w_actual = ReadU32(actual + i);
      if (w_en >= 0x00401000u && w_en < 0x00DA0000u && w_actual != w_en) {
        uintptr_t mapped = 0;
        if (LookupActive(w_en, &mapped)) {
          if (w_actual != mapped) return false;
        } else {
          // Embedded VA not directly in table (e.g. local float/string): must stay within plausible build shift.
          const int32_t d = static_cast<int32_t>(w_actual - w_en);
          if (d < -0x4000 || d > 0x4000) return false;
        }
        i += 4;
        continue;
      }
    }
    // 2. E8/E9 rel32 call/jmp: opcode must match, rel32 target may shift between builds.
    if (i + 5 <= len && (en_sig[i] == 0xE8 || en_sig[i] == 0xE9)) {
      if (actual[i] != en_sig[i]) return false;
      i += 5;
      continue;
    }
    // 3. 0F 80..8F rel32 conditional jump: 2-byte opcode must match, rel32 may shift.
    if (i + 6 <= len && en_sig[i] == 0x0F && en_sig[i + 1] >= 0x80 && en_sig[i + 1] <= 0x8F) {
      if (actual[i] != en_sig[i] || actual[i + 1] != en_sig[i + 1]) return false;
      i += 6;
      continue;
    }
    // 4. Exact byte match for all opcodes, ModR/M, SIB, struct offsets and constants.
    if (actual[i] != en_sig[i]) return false;
    ++i;
  }
  return true;
}

bool ss_sig_match(uintptr_t en_va, const uint8_t* en_sig, size_t len) {
  const uintptr_t actual = ss_addr(en_va);
  if (!actual) return false;
  return ss_sig_match_at(actual, en_sig, len);
}

// Exposed for test/addrstest.cpp
size_t ss_addrs_table_count() { return kAddrMapCount; }
bool ss_addrs_table_entry(size_t i, uint32_t* en_out, uint32_t* ru_out, uint32_t* pl_out) {
  if (i >= kAddrMapCount) return false;
  *en_out = kAddrMap[i].en;
  *ru_out = kAddrMap[i].ru;
  *pl_out = kAddrMap[i].pl;
  return true;
}
