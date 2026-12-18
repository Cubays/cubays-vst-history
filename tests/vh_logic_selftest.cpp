// Offline selftest of vst-history's decision logic (src/vh_logic.*). No Cubase, no Cubays SDK, no Windows header, no framework.
// Every function of the unit is covered, with the values at, just below and just above each threshold. Time and every
// other outside state are arguments, so a run is deterministic. Exit code 0 = all passed.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>
#include "vh_logic.h"

using namespace vhlogic;

// makeRoomLocked scans with a SnapshotPicker under g_mx, where it must not allocate: it holds no heap member.
static_assert(std::is_trivially_copyable<SnapshotPicker>::value && std::is_trivially_destructible<SnapshotPicker>::value,
              "SnapshotPicker must stay allocation free");

static int g_fail = 0, g_checks = 0, g_tests = 0, g_testsFailed = 0;
static int g_failAtTestStart = 0;

#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

[[maybe_unused]] static std::string show(const std::string& v) { return "\"" + v + "\""; }
[[maybe_unused]] static std::string show(const char* v) { return std::string("\"") + v + "\""; }
[[maybe_unused]] static std::string show(bool v) { return v ? "true" : "false"; }
[[maybe_unused]] static std::string show(long long v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(unsigned long long v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(int v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(long v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(unsigned v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(unsigned long v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(double v) { return std::to_string(v); }
[[maybe_unused]] static std::string show(float v) { return std::to_string(v); }
#define CHECK_EQ(a, b) do { ++g_checks; auto&& va_ = (a); auto&& vb_ = (b); \
    if (!(va_ == vb_)) { ++g_fail; std::printf("FAIL %s:%d: %s == %s  (%s vs %s)\n", __FILE__, __LINE__, #a, #b, show(va_).c_str(), show(vb_).c_str()); } } while (0)

struct Test { const char* name; void (*fn)(); };
static std::vector<Test>& tests() { static std::vector<Test> t; return t; }
struct Reg { Reg(const char* n, void (*f)()) { tests().push_back({ n, f }); } };
#define TEST(name) static void name(); static Reg reg_##name(#name, name); static void name()

constexpr uint64_t MiB = 1u << 20;

// ---------------------------------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------------------------------

TEST(lowerTrim_)
{
    CHECK_EQ(lowerTrim(""), std::string(""));
    CHECK_EQ(lowerTrim("   "), std::string(""));
    CHECK_EQ(lowerTrim("AbC"), std::string("abc"));
    CHECK_EQ(lowerTrim("  Foo\t"), std::string("foo"));
    CHECK_EQ(lowerTrim("\"Bar\""), std::string("bar"));
    CHECK_EQ(lowerTrim(" \" Baz \" "), std::string("baz"));
    CHECK_EQ(lowerTrim("a b"), std::string("a b"));                   // inner blanks stay
    CHECK_EQ(lowerTrim("'q'"), std::string("'q'"));                   // only double quotes are trimmed
    CHECK_EQ(lowerTrim("X\r\n"), std::string("x"));                   // CR LF are trimmed at the end ...
    CHECK_EQ(lowerTrim("\r\nX"), std::string("\r\nx"));               // ... not at the start
    CHECK_EQ(lowerTrim("\tX\t"), std::string("x"));
}

TEST(parseEnabled_)
{
    for (const char* off : { "false", "FALSE", " False ", "0", " 0 ", "off", "OFF", "no", "No", "\"no\"", "\"false\"" })
        CHECK(!parseEnabled(off));
    for (const char* on : { "true", "1", "on", "yes", "", "garbage", "falsey", "00", "nope", "2" })
        CHECK(parseEnabled(on));
}

TEST(splitClassList_)
{
    using V = std::vector<std::string>;
    CHECK(splitClassList("") == V{});
    CHECK(splitClassList("a") == V{ "a" });
    CHECK(splitClassList("a,b;c d\ne") == (V{ "a", "b", "c", "d", "e" }));
    CHECK(splitClassList(" A , ,B ") == (V{ "a", "b" }));
    CHECK(splitClassList(",,;;  \n") == V{});
    CHECK(splitClassList("\"Foo\",bar") == (V{ "foo", "bar" }));
    CHECK(splitClassList("a\r\nb") == (V{ "a", "b" }));               // CR trimmed off the end of "a\r"
    CHECK(splitClassList("a\tb") == (V{ "a\tb" }));                   // a tab is not a separator
    CHECK(splitClassList("HALION") == V{ "halion" });
}

TEST(parseMinBurst_)
{
    CHECK_EQ(parseMinBurst("0"), 2);          // below the range: the default
    CHECK_EQ(parseMinBurst("1"), 1);          // lowest accepted
    CHECK_EQ(parseMinBurst("2"), 2);
    CHECK_EQ(parseMinBurst("3"), 3);
    CHECK_EQ(parseMinBurst("63"), 63);
    CHECK_EQ(parseMinBurst("64"), 64);        // highest accepted
    CHECK_EQ(parseMinBurst("65"), 2);         // above: the default
    CHECK_EQ(parseMinBurst("-1"), 2);
    CHECK_EQ(parseMinBurst(""), 2);
    CHECK_EQ(parseMinBurst("abc"), 2);
    CHECK_EQ(parseMinBurst("3x"), 3);         // strtol: leading digits count
    CHECK_EQ(parseMinBurst(" 5"), 5);
    CHECK_EQ(parseMinBurst("99999999999999999999"), 2);
    CHECK_EQ(kDefaultMinBurstChanges, 2);
    CHECK_EQ(kMinBurstChangesMin, 1);
    CHECK_EQ(kMinBurstChangesMax, 64);
}

// A reader over a map that records the keys it was asked for, in order.
struct FakeSettings {
    std::map<std::string, std::string> kv;
    mutable std::vector<std::string> asked;
    SettingReader reader() const
    {
        return [this](const char* key, std::string& out) {
            asked.push_back(key);
            auto it = kv.find(key);
            if (it == kv.end()) return false;
            out = it->second;
            return true;
        };
    }
};

TEST(sizeSetting_)
{
    FakeSettings s;
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(777));          // neither key: the default
    CHECK((s.asked == std::vector<std::string>{ "b", "m" }));
    s.asked.clear();
    s.kv["b"] = "1024";
    s.kv["m"] = "9";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(1024));         // bytes win ...
    CHECK((s.asked == std::vector<std::string>{ "b" }));                    // ... and the MB key is not even read
    s.kv["b"] = "0";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(9) << 20);      // 0 bytes = not set: MB
    s.kv["b"] = "junk";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(9) << 20);
    s.kv["m"] = "0";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(777));
    s.kv["m"] = "1";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(1) << 20);      // boundary: 1 MB
    s.kv["b"] = "1";
    CHECK_EQ(sizeSetting(s.reader(), "b", "m", 777), size_t(1));            // boundary: 1 byte
    CHECK_EQ(sizeSetting(s.reader(), nullptr, "m", 777), size_t(1) << 20);  // a missing key name is skipped
    CHECK_EQ(sizeSetting(s.reader(), "b", nullptr, 777), size_t(1));
    CHECK_EQ(sizeSetting(s.reader(), nullptr, nullptr, 777), size_t(777));
}

TEST(parseSettings_defaults)
{
    FakeSettings s;
    Settings r = parseSettings(s.reader());
    CHECK(r.enabled);
    CHECK(r.insertsEnabled);
    CHECK(r.carrierEnabled);
    CHECK(r.optOut.empty());
    CHECK((r.carrierList == std::vector<std::string>{ "5653544e694b37", "5653544e694b38" }));   // Kontakt 7, Kontakt 8
    CHECK_EQ(r.minBurst, 2);
    CHECK_EQ(r.capState, size_t(8) << 20);
    CHECK_EQ(r.capTotal, size_t(128) << 20);
    CHECK_EQ(kDefaultCapStateBytes, size_t(8388608));
    CHECK_EQ(kDefaultCapTotalBytes, size_t(134217728));
    // the keys are read in this order, nothing else is asked
    CHECK((s.asked == std::vector<std::string>{ "wholePresetUndo", "wholePresetUndoInserts", "optOutPlugins", "loadUndo", "loadUndoPlugins",
                                                "wholeStateMinParams", "capStateBytes", "capStateMB", "capTotalBytes", "capTotalMB" }));
}

TEST(parseSettings_values)
{
    FakeSettings s;
    s.kv["wholePresetUndo"] = "off";
    s.kv["wholePresetUndoInserts"] = "No";
    s.kv["optOutPlugins"] = "HALion, groove;Serum";
    s.kv["loadUndo"] = "false";
    s.kv["loadUndoPlugins"] = "AbC,def";
    s.kv["wholeStateMinParams"] = "5";
    s.kv["capStateMB"] = "2";
    s.kv["capTotalBytes"] = "4096";
    Settings r = parseSettings(s.reader());
    CHECK(!r.enabled);
    CHECK(!r.insertsEnabled);
    CHECK(!r.carrierEnabled);
    CHECK((r.optOut == std::vector<std::string>{ "halion", "groove", "serum" }));
    CHECK((r.carrierList == std::vector<std::string>{ "abc", "def" }));      // present: replaces the default list
    CHECK_EQ(r.minBurst, 5);
    CHECK_EQ(r.capState, size_t(2) << 20);
    CHECK_EQ(r.capTotal, size_t(4096));
}

TEST(parseSettings_edges)
{
    {   // loadUndoPlugins present but empty: no plug-in gets a carrier entry (not the default list)
        FakeSettings s;
        s.kv["loadUndoPlugins"] = "";
        CHECK(parseSettings(s.reader()).carrierList.empty());
    }
    {   // out-of-range burst count falls back to the default, bad bool text means "on"
        FakeSettings s;
        s.kv["wholeStateMinParams"] = "65";
        s.kv["wholePresetUndo"] = "maybe";
        Settings r = parseSettings(s.reader());
        CHECK_EQ(r.minBurst, 2);
        CHECK(r.enabled);
    }
    {   // every boundary of wholeStateMinParams through the whole parse
        struct Case { const char* txt; int want; };
        for (const Case& c : { Case{ "0", 2 }, Case{ "1", 1 }, Case{ "64", 64 }, Case{ "65", 2 } }) {
            FakeSettings s;
            s.kv["wholeStateMinParams"] = c.txt;
            CHECK_EQ(parseSettings(s.reader()).minBurst, c.want);
        }
    }
}

TEST(settingsDue_)
{
    CHECK(settingsDue(0, 0, 5000));               // never read
    CHECK(settingsDue(0, 123456, 5000));
    CHECK(!settingsDue(1000, 1000, 5000));
    CHECK(!settingsDue(1000, 5999, 5000));        // just below the age
    CHECK(settingsDue(1000, 6000, 5000));         // at the age
    CHECK(settingsDue(1000, 6001, 5000));         // just above
    CHECK(settingsDue(1000, 1000, 0));            // no rate limit
    CHECK(!settingsDue(1000, 1999, 1000));
    CHECK(settingsDue(1000, 2000, 1000));
}

// ---------------------------------------------------------------------------------------------------------------------
// Opt-out matching
// ---------------------------------------------------------------------------------------------------------------------

TEST(classMatchesAny_)
{
    using V = std::vector<std::string>;
    CHECK(!classMatchesAny(V{}, "anything"));
    CHECK(!classMatchesAny(V{ "xyz" }, "56535448616c696f6e"));
    CHECK(classMatchesAny(V{ "616c" }, "56535448616c696f6e"));         // hex class ids match by fragment
    CHECK(classMatchesAny(V{ "halion" }, "halion7"));                  // substring at the start
    CHECK(classMatchesAny(V{ "halion" }, "my-halion"));                // at the end
    CHECK(classMatchesAny(V{ "alio" }, "halion"));                     // in the middle
    CHECK(classMatchesAny(V{ "halion" }, "halion"));                   // whole
    CHECK(!classMatchesAny(V{ "halion" }, "halio"));                   // the id is shorter than the fragment
    CHECK(!classMatchesAny(V{ "Halion" }, "halion"));                  // exact case: callers lower-case both
    CHECK(!classMatchesAny(V{ "" }, "halion"));                        // an empty fragment matches nothing
    CHECK(!classMatchesAny(V{ "" }, ""));
    CHECK(classMatchesAny(V{ "", "serum" }, "xserumx"));
    CHECK(classMatchesAny(V{ "nope", "serum" }, "xserumx"));
    CHECK(!classMatchesAny(V{ "nope", "none" }, "xserumx"));
}

TEST(classIdFromNodeName_)
{
    CHECK_EQ(classIdFromNodeName(L""), std::string(""));
    CHECK_EQ(classIdFromNodeName(L"ABCDEF-12"), std::string("ABCDEF"));
    CHECK_EQ(classIdFromNodeName(L"-5"), std::string(""));
    CHECK_EQ(classIdFromNodeName(L"NoDash"), std::string("NoDash"));
    std::wstring w31(31, L'a'), w32(32, L'b'), w33(33, L'c');
    CHECK_EQ(classIdFromNodeName(w31 + L"-1").size(), size_t(31));
    CHECK_EQ(classIdFromNodeName(w32 + L"-1").size(), size_t(32));   // at the limit
    CHECK_EQ(classIdFromNodeName(w33 + L"-1"), std::string(32, 'c'));  // above it: cut at 32
    CHECK_EQ(classIdFromNodeName(w32), std::string(32, 'b'));
    CHECK_EQ(classIdFromNodeName(std::wstring(L"a") + wchar_t(0xE9) + L"b-1"), std::string("a?b"));   // non-ASCII becomes '?'
    CHECK_EQ(classIdFromNodeName(std::wstring(1, wchar_t(127)) + L"-"), std::string(1, char(127)));   // 127 stays
    CHECK_EQ(classIdFromNodeName(std::wstring(1, wchar_t(128)) + L"-"), std::string("?"));            // 128 is cut to '?'
}

// The three inputs of wholeStateAllowed are read through callables; this counts the reads of each.
struct AllowedReads { int enabled = 0, insertsEnabled = 0, classId = 0; };
static bool allowed(bool en, bool insEn, bool insert, const std::vector<std::string>& optOut, const char* cls, AllowedReads& r)
{
    return wholeStateAllowed([&] { ++r.enabled; return en; }, [&] { ++r.insertsEnabled; return insEn; }, insert, optOut,
                             [&] { ++r.classId; return std::string(cls); });
}

TEST(wholeStateAllowed_)
{
    using V = std::vector<std::string>;
    AllowedReads r;
    // master switch
    CHECK(!allowed(false, true, false, V{}, "x", r));
    CHECK(!allowed(false, true, true, V{}, "x", r));
    CHECK_EQ(r.enabled, 2);
    CHECK_EQ(r.insertsEnabled, 0);                                          // off: the insert switch is not even read
    CHECK_EQ(r.classId, 0);                                                 // nor the class id
    // insert switch applies to inserts only
    r = AllowedReads();
    CHECK(!allowed(true, false, true, V{}, "x", r));
    CHECK_EQ(r.insertsEnabled, 1);
    CHECK(allowed(true, false, false, V{}, "x", r));
    CHECK_EQ(r.insertsEnabled, 1);                                          // an instrument does not read it
    CHECK(allowed(true, true, true, V{}, "x", r));
    CHECK_EQ(r.insertsEnabled, 2);
    CHECK_EQ(r.enabled, 3);
    CHECK_EQ(r.classId, 0);                                                 // an empty opt-out list never reads the class id
    // opt-out list
    CHECK(!allowed(true, true, false, V{ "halion" }, "halion7", r));
    CHECK_EQ(r.classId, 1);
    CHECK(allowed(true, true, false, V{ "halion" }, "serum2", r));
    CHECK(!allowed(true, true, true, V{ "x", "serum" }, "serum2", r));
    CHECK(allowed(true, true, false, V{ "" }, "serum2", r));                // an empty entry opts nothing out
    CHECK_EQ(r.classId, 4);
}

// ---------------------------------------------------------------------------------------------------------------------
// Memory caps
// ---------------------------------------------------------------------------------------------------------------------

TEST(perStateCap_)
{
    const size_t cap = kDefaultCapStateBytes;                       // 8 MiB
    CHECK(!stateOverPerStateCap(0, cap));
    CHECK(!stateOverPerStateCap(cap - 1, cap));                     // just below
    CHECK(!stateOverPerStateCap(cap, cap));                         // at: still fits
    CHECK(stateOverPerStateCap(cap + 1, cap));                      // just above
    CHECK(stateOverPerStateCap(1, 0));
}

TEST(roomNeeded_)
{
    CHECK_EQ(roomNeeded(0), size_t(64));
    CHECK_EQ(roomNeeded(7), size_t(71));                            // 7 >> 3 = 0
    CHECK_EQ(roomNeeded(8), size_t(73));                            // 8 >> 3 = 1
    CHECK_EQ(roomNeeded(1000), size_t(1000 + 125 + 64));
    CHECK_EQ(roomNeeded(MiB), size_t(MiB + MiB / 8 + 64));
}

TEST(totalCap_)
{
    const size_t cap = kDefaultCapTotalBytes;                       // 128 MiB
    CHECK(fitsUnderTotalCap(0, 0, cap));
    CHECK(fitsUnderTotalCap(cap - 100, 99, cap));                   // just below
    CHECK(fitsUnderTotalCap(cap - 100, 100, cap));                  // exactly at the cap: fits
    CHECK(!fitsUnderTotalCap(cap - 100, 101, cap));                 // just above
    CHECK(!fitsUnderTotalCap(cap, 1, cap));
    CHECK(fitsUnderTotalCap(cap, 0, cap));
    CHECK(!fitsUnderTotalCap(1, 0, 0));
}

TEST(overCapTableFull_)
{
    CHECK(!overCapTableFull(0));
    CHECK(!overCapTableFull(1023));
    CHECK(!overCapTableFull(1024));                                 // at
    CHECK(overCapTableFull(1025));                                  // just above
}

// groupFreesMemory with use counts read through callables; reads = "B", "A" in the order they were made.
static bool frees(bool undone, bool hasB, bool hasA, long bUses, long aUses, std::string* reads = nullptr)
{
    std::string r;
    bool res = groupFreesMemory(undone, hasB, hasA, [&] { r += 'B'; return bUses; }, [&] { r += 'A'; return aUses; });
    if (reads) *reads = r;
    return res;
}

TEST(groupFreesMemory_)
{
    //                undone  hasB   hasA   bUses aUses
    CHECK(frees(false, true,  true,  1, 1));
    CHECK(frees(false, true,  false, 1, 0));
    CHECK(frees(false, false, true,  0, 1));
    CHECK(frees(false, true,  true,  2, 1));        // one unshared state is enough
    CHECK(frees(false, true,  true,  1, 2));
    CHECK(!frees(false, true,  true,  2, 2));       // both shared: nothing would be freed
    CHECK(!frees(false, true,  false, 2, 0));
    CHECK(!frees(false, false, false, 0, 0));       // no state at all
    CHECK(!frees(false, false, false, 1, 1));       // use counts of absent states do not count
    CHECK(!frees(true,  true,  true,  1, 1));       // an undone group is pinned (its "after" is needed for Redo)
    CHECK(!frees(false, true,  false, 0, 0));       // use count 0 is not 1
    CHECK(!frees(false, true,  false, 3, 0));
    // a use count is read only for a state that is there, "after" only when "before" did not decide, nothing for a pinned group
    std::string rd;
    frees(false, true, true, 1, 1, &rd);   CHECK_EQ(rd, std::string("B"));
    frees(false, true, true, 2, 1, &rd);   CHECK_EQ(rd, std::string("BA"));
    frees(false, false, true, 0, 1, &rd);  CHECK_EQ(rd, std::string("A"));
    frees(false, true, false, 2, 0, &rd);  CHECK_EQ(rd, std::string("B"));
    frees(false, false, false, 1, 1, &rd); CHECK_EQ(rd, std::string(""));
    frees(true, true, true, 1, 1, &rd);    CHECK_EQ(rd, std::string(""));
}

struct SnapOffer { bool present; long uses; size_t bytes; };
// Scans the snapshots in order the way makeRoomLocked does: the index of the last one offer() accepted (-1 = none), and the
// indexes whose bytes() was read.
static int pickSnap(const std::vector<SnapOffer>& snaps, std::vector<int>* bytesRead = nullptr)
{
    SnapshotPicker picker;
    int big = -1;
    for (size_t i = 0; i < snaps.size(); ++i) {
        const SnapOffer& s = snaps[i];
        if (picker.offer(s.present, s.uses, [&] { if (bytesRead) bytesRead->push_back(int(i)); return s.bytes; })) big = int(i);
    }
    return big;
}

TEST(snapshotPicker_)
{
    CHECK_EQ(pickSnap({}), -1);
    CHECK_EQ(pickSnap({ { false, 0, 0 } }), -1);
    CHECK_EQ(pickSnap({ { true, 2, 100 } }), -1);                                          // shared: dropping frees nothing
    CHECK_EQ(pickSnap({ { true, 1, 100 } }), 0);
    CHECK_EQ(pickSnap({ { true, 1, 0 } }), 0);                                             // a 0 B snapshot is still a candidate
    CHECK_EQ(pickSnap({ { true, 1, 100 }, { true, 1, 300 }, { true, 1, 200 } }), 1);       // the largest
    CHECK_EQ(pickSnap({ { true, 1, 300 }, { true, 1, 300 } }), 0);                         // a tie: the first
    CHECK_EQ(pickSnap({ { true, 1, 299 }, { true, 1, 300 } }), 1);                         // just above
    CHECK_EQ(pickSnap({ { true, 1, 300 }, { true, 1, 299 } }), 0);                         // just below
    CHECK_EQ(pickSnap({ { true, 2, 900 }, { true, 1, 100 } }), 1);                         // a bigger but shared one is skipped
    CHECK_EQ(pickSnap({ { false, 1, 900 }, { true, 1, 100 } }), 1);                        // so is an absent one
    CHECK_EQ(pickSnap({ { true, 2, 900 }, { false, 0, 0 } }), -1);
    CHECK_EQ(pickSnap({ { true, 1, 100 }, { true, 1, 200 }, { true, 1, 150 }, { true, 1, 400 } }), 3);   // a later, bigger one replaces it
    CHECK_EQ(pickSnap({ { true, 1, 400 }, { true, 1, 100 }, { true, 1, 400 } }), 0);                      // equal later one does not
    // bytes() is read only for a snapshot that is present with use count 1 (once each)
    std::vector<int> rd;
    pickSnap({ { false, 0, 0 }, { true, 2, 900 }, { true, 1, 100 }, { true, 1, 50 }, { false, 1, 7 }, { true, 3, 1 } }, &rd);
    CHECK((rd == std::vector<int>{ 2, 3 }));
    // a picker is fresh each pass (makeRoomLocked starts one per eviction)
    CHECK_EQ(pickSnap({ { true, 1, 10 } }), 0);
}

TEST(overCapAtLoad_)
{
    const size_t cap = 1000;
    CHECK(!overCapAtLoad(false, 0, false, 0, cap));                 // nothing known about the device
    CHECK(!overCapAtLoad(true, cap - 1, false, 0, cap));
    CHECK(!overCapAtLoad(true, cap, false, 0, cap));                // at the cap: not over
    CHECK(overCapAtLoad(true, cap + 1, false, 0, cap));             // just above
    CHECK(!overCapAtLoad(false, cap + 1, false, 0, cap));           // a size without a table entry is ignored
    CHECK(!overCapAtLoad(false, 0, true, cap, cap));
    CHECK(overCapAtLoad(false, 0, true, cap + 1, cap));             // the recorded size of an insert
    CHECK(!overCapAtLoad(false, 0, true, cap - 1, cap));
    CHECK(overCapAtLoad(true, 0, true, cap + 1, cap));              // either one is enough
    CHECK(overCapAtLoad(true, cap + 1, true, 0, cap));
    CHECK(!overCapAtLoad(true, cap, true, cap, cap));
    CHECK(!overCapAtLoad(false, 0, false, cap + 5, cap));           // a record that does not exist
}

// ---------------------------------------------------------------------------------------------------------------------
// Echo window
// ---------------------------------------------------------------------------------------------------------------------

TEST(devStateDefaults_)
{
    DevState d;
    CHECK(d.dirty);                         // a new device has no usable snapshot
    CHECK(!d.failed);
    CHECK(!d.seen);
    CHECK(!d.echoLogged);
    CHECK(!d.swPending && !d.swStarted && !d.inLoad && !d.insert && !d.editorSeen && !d.carNoBeforeLogged);
    CHECK_EQ(d.lastEventMs, uint64_t(0));
    CHECK_EQ(d.retryAtMs, uint64_t(0));
    CHECK_EQ(d.ignoreUntilMs, uint64_t(0));
    CHECK_EQ(d.applyMs, uint64_t(0));
    CHECK_EQ(d.swMs, uint64_t(0));
    CHECK_EQ(d.carMs, uint64_t(0));
    CHECK_EQ(d.carFirstMs, uint64_t(0));
    CHECK_EQ(d.carIgnoreUntilMs, uint64_t(0));
    CHECK_EQ(d.lastBytes, size_t(0));
    CHECK(d.restored.empty());
}

TEST(inEchoWindow_)
{
    CHECK(inEchoWindow(999, 1000));         // just inside
    CHECK(!inEchoWindow(1000, 1000));       // at the end: closed
    CHECK(!inEchoWindow(1001, 1000));
    CHECK(!inEchoWindow(0, 0));
}

TEST(isEchoValue_)
{
    CHECK(isEchoValue(0.5f, 0.5f));
    CHECK(isEchoValue(0.0f, 0.0f));
    CHECK(isEchoValue(0.0f, 0.9e-5f));
    CHECK(isEchoValue(0.9e-5f, 0.0f));
    CHECK(isEchoValue(std::nextafter(1e-5f, 0.0f), 0.0f));          // the largest float below the threshold
    CHECK(!isEchoValue(1e-5f, 0.0f));                               // at the threshold: a different value
    CHECK(!isEchoValue(std::nextafter(1e-5f, 1.0f), 0.0f));         // just above
    CHECK(!isEchoValue(0.0f, 1e-3f));
    CHECK(!isEchoValue(1.0f, 0.0f));
    CHECK(!isEchoValue(-1e-5f, 0.0f));
}

TEST(echoWindowMs_)
{
    CHECK_EQ(echoWindowMs(0), uint64_t(500));                       // the 0.5 s ignore after our own restore
    CHECK_EQ(echoWindowMs(1), uint64_t(500));
    CHECK_EQ(echoWindowMs(MiB - 1), uint64_t(999));                 // 500 ms per MiB, rounded down
    CHECK_EQ(echoWindowMs(MiB), uint64_t(1000));
    CHECK_EQ(echoWindowMs(MiB + 1), uint64_t(1000));
    CHECK_EQ(echoWindowMs(2 * MiB), uint64_t(1500));
    CHECK_EQ(echoWindowMs(4 * MiB), uint64_t(2500));
    CHECK_EQ(echoWindowMs(8 * MiB - 1), uint64_t(4499));            // just below the cap of the extra
    CHECK_EQ(echoWindowMs(8 * MiB), uint64_t(4500));                // at it: 500 + 4000
    CHECK_EQ(echoWindowMs(8 * MiB + 1), uint64_t(4500));            // above: the extra stays at 4000
    CHECK_EQ(echoWindowMs(1000 * MiB), uint64_t(4500));
}

TEST(slideEchoWindow_)
{
    // the echo goes on: the window is kept open kEchoSlideMs from now ...
    CHECK_EQ(slideEchoWindow(1000, 500, 900), uint64_t(1400));
    CHECK_EQ(slideEchoWindow(1000, 500, 100), uint64_t(1000));      // ... but never shortened
    CHECK_EQ(slideEchoWindow(1000, 500, 500), uint64_t(1000));      // now + 500 == until
    CHECK_EQ(slideEchoWindow(1000, 500, 501), uint64_t(1001));      // just above
    // ... and never past applyMs + kEchoMaxMs (10 s after the restore)
    CHECK_EQ(slideEchoWindow(5000, 0, 9499), uint64_t(9999));       // just below the bound
    CHECK_EQ(slideEchoWindow(5000, 0, 9500), uint64_t(10000));      // exactly at it
    CHECK_EQ(slideEchoWindow(5000, 0, 9501), uint64_t(10000));      // above: stays at it
    CHECK_EQ(slideEchoWindow(5000, 0, 50000), uint64_t(10000));
    CHECK_EQ(slideEchoWindow(12000, 0, 5000), uint64_t(12000));     // an already longer window is not cut
    CHECK_EQ(slideEchoWindow(12000, 0, 20000), uint64_t(12000));
    CHECK_EQ(slideEchoWindow(0, 1000, 1000), uint64_t(1500));
}

TEST(shouldClearRestored_)
{
    DevState d;
    d.ignoreUntilMs = 1000;
    CHECK(!shouldClearRestored(d, 5000));                           // nothing to clear
    d.restored[0x1069] = 0.5f;
    CHECK(!shouldClearRestored(d, 999));                            // window still open
    CHECK(shouldClearRestored(d, 1000));                            // at the end
    CHECK(shouldClearRestored(d, 1001));
}

TEST(markRestored_)
{
    DevState d;
    d.dirty = true; d.failed = true; d.swPending = true; d.carMs = 77; d.echoLogged = true; d.insert = true; d.swStarted = true;
    d.carFirstMs = 5; d.retryAtMs = 9;
    std::unordered_map<uint32_t, float> r{ { 0x1069, 0.25f }, { 0x106a, 0.75f } };
    markRestored(d, 10000, 0, std::move(r));
    CHECK(!d.dirty);
    CHECK(!d.failed);
    CHECK(!d.swPending);
    CHECK(!d.echoLogged);
    CHECK_EQ(d.carMs, uint64_t(0));
    CHECK_EQ(d.lastEventMs, uint64_t(10000));
    CHECK_EQ(d.applyMs, uint64_t(10000));
    CHECK_EQ(d.ignoreUntilMs, uint64_t(10500));                     // the 0.5 s window
    CHECK_EQ(d.carIgnoreUntilMs, uint64_t(11500));                  // at least kCarrierApplyIgnoreMs
    CHECK_EQ(d.restored.size(), size_t(2));
    CHECK(d.restored.at(0x1069) == 0.25f);
    CHECK(d.insert && d.swStarted);                                 // untouched
    CHECK_EQ(d.carFirstMs, uint64_t(5));
    CHECK_EQ(d.retryAtMs, uint64_t(9));

    // the carrier ignore is the longer of 1.5 s and the echo window
    DevState e;
    markRestored(e, 1000, MiB, {});                                 // echo 1000 ms: under 1500
    CHECK_EQ(e.ignoreUntilMs, uint64_t(2000));
    CHECK_EQ(e.carIgnoreUntilMs, uint64_t(2500));
    markRestored(e, 1000, 2 * MiB, {});                             // echo 1500 ms: equal
    CHECK_EQ(e.ignoreUntilMs, uint64_t(2500));
    CHECK_EQ(e.carIgnoreUntilMs, uint64_t(2500));
    markRestored(e, 1000, 2 * MiB + 2100, {});                      // echo 1501 ms: above
    CHECK_EQ(e.ignoreUntilMs, uint64_t(2501));
    CHECK_EQ(e.carIgnoreUntilMs, uint64_t(2501));
    markRestored(e, 1000, 100 * MiB, {});                           // the cap: 4500 ms
    CHECK_EQ(e.ignoreUntilMs, uint64_t(5500));
    CHECK_EQ(e.carIgnoreUntilMs, uint64_t(5500));
    CHECK(e.restored.empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// A tracked edit
// ---------------------------------------------------------------------------------------------------------------------

struct Probe {
    uint32_t tag = 0x1069;
    float    norm = 0.0f;
    int      tagCalls = 0, normCalls = 0;
};

static EditNote edit(DevState& d, uint64_t now, Probe& p, bool haveVal = true, bool haveSnap = false, bool havePre = false)
{
    return noteEdit(d, now, haveVal, [&p] { ++p.tagCalls; return p.tag; }, [&p] { ++p.normCalls; return p.norm; }, haveSnap, havePre);
}

TEST(noteEdit_plain)
{
    DevState d;
    Probe p;
    EditNote n = edit(d, 5000, p);
    CHECK(n.record && !n.logEcho && !n.dropSwitchBefore && !n.takePreBurst);
    CHECK_EQ(d.lastEventMs, uint64_t(5000));
    CHECK(d.dirty);
    CHECK(!d.failed);
    CHECK_EQ(p.tagCalls, 0);                                        // no echo window: the value is never read
    CHECK_EQ(p.normCalls, 0);
    d.failed = true;
    edit(d, 5100, p);
    CHECK(!d.failed);                                               // an edit retries a failed capture
    CHECK_EQ(d.lastEventMs, uint64_t(5100));
}

TEST(noteEdit_echo)
{
    DevState d;
    Probe p;
    d.ignoreUntilMs = 10000; d.applyMs = 9500;
    d.restored[0x1069] = 0.25f;
    d.restored[0x106a] = 0.75f;
    d.lastEventMs = 9500; d.dirty = false;

    p.tag = 0x1069; p.norm = 0.25f;                                 // the plug-in re-sends the restored value
    EditNote n = edit(d, 9600, p, true, true, false);
    CHECK(!n.record);
    CHECK(n.logEcho);                                               // the first dropped echo of this restore is logged
    CHECK(d.echoLogged);
    CHECK_EQ(d.ignoreUntilMs, uint64_t(10100));                     // slid to now + 500: the window is longer, never shorter
    CHECK_EQ(p.tagCalls, 1);
    CHECK_EQ(p.normCalls, 1);
    CHECK_EQ(d.lastEventMs, uint64_t(9500));                        // an echo is not an edit: nothing else changes
    CHECK(!d.dirty);
    CHECK(!n.takePreBurst);

    n = edit(d, 10000, p);                                          // still inside the slid window; the second echo is not logged again
    CHECK(!n.record);
    CHECK(!n.logEcho);
    CHECK_EQ(d.ignoreUntilMs, uint64_t(10500));

    p.norm = 0.26f;                                                 // another value of the same parameter: the user's edit
    n = edit(d, 10100, p);
    CHECK(n.record);
    CHECK(d.dirty);
    CHECK_EQ(d.lastEventMs, uint64_t(10100));
    CHECK_EQ(d.ignoreUntilMs, uint64_t(10500));                     // the window is not extended by a real edit
    CHECK_EQ(d.restored.size(), size_t(2));                         // and the table stays while the window is open

    p.tag = 0x2000; p.norm = 0.25f;                                 // a parameter that was not restored
    p.normCalls = 0;
    n = edit(d, 10200, p);
    CHECK(n.record);
    CHECK_EQ(p.normCalls, 0);                                       // its value is not read
}

TEST(noteEdit_echoBounds)
{
    DevState d;
    Probe p;
    d.ignoreUntilMs = 10000; d.applyMs = 5000;                      // the window may slide to applyMs + 10 s = 15000, no further
    d.restored[0x1069] = 0.5f;
    p.norm = 0.5f;
    CHECK(!edit(d, 9999, p).record);                                // just inside the window
    CHECK_EQ(d.ignoreUntilMs, uint64_t(10499));                     // slid to now + 500
    d.ignoreUntilMs = 14800;
    CHECK(!edit(d, 14700, p).record);
    CHECK_EQ(d.ignoreUntilMs, uint64_t(15000));                     // capped at applyMs + kEchoMaxMs
    CHECK(!edit(d, 14999, p).record);
    CHECK_EQ(d.ignoreUntilMs, uint64_t(15000));
    EditNote n = edit(d, 15000, p);                                 // at the end of the window: an ordinary edit, the table is cleared
    CHECK(n.record);
    CHECK(d.restored.empty());
}

TEST(noteEdit_windowEdges)
{
    {   // now == ignoreUntil: the window is closed, the table of restored values is dropped
        DevState d; Probe p;
        d.ignoreUntilMs = 1000; d.restored[0x1069] = 0.5f; p.norm = 0.5f;
        CHECK(edit(d, 1000, p).record);
        CHECK(d.restored.empty());
        CHECK_EQ(p.tagCalls, 0);
    }
    {   // one ms earlier it is an echo
        DevState d; Probe p;
        d.ignoreUntilMs = 1000; d.restored[0x1069] = 0.5f; p.norm = 0.5f;
        CHECK(!edit(d, 999, p).record);
    }
    {   // no value object: the echo test is skipped, the edit is recorded
        DevState d; Probe p;
        d.ignoreUntilMs = 1000; d.restored[0x1069] = 0.5f; p.norm = 0.5f;
        CHECK(edit(d, 500, p, false).record);
        CHECK_EQ(p.tagCalls, 0);
        CHECK_EQ(d.restored.size(), size_t(1));
    }
    {   // inside the window but nothing restored: nothing to compare
        DevState d; Probe p;
        d.ignoreUntilMs = 1000;
        CHECK(edit(d, 500, p).record);
        CHECK_EQ(p.tagCalls, 0);
    }
    {   // the value differs by just under / at the echo threshold
        DevState d; Probe p;
        d.ignoreUntilMs = 1000; d.restored[0x1069] = 0.0f;
        p.norm = std::nextafter(1e-5f, 0.0f);
        CHECK(!edit(d, 500, p).record);
        p.norm = 1e-5f;
        CHECK(edit(d, 500, p).record);
    }
}

TEST(noteEdit_burstStart)
{
    // an announced switch: the first tracked edit must follow its trigger within kBurstStartMs (0.3 s)
    struct Case { uint64_t age; bool started; };
    for (const Case& c : { Case{ 0, true }, Case{ 299, true }, Case{ 300, true }, Case{ 301, false }, Case{ 5000, false } }) {
        DevState d; Probe p;
        d.swPending = true; d.swStarted = false; d.swMs = 10000;
        EditNote n = edit(d, 10000 + c.age, p);
        CHECK(n.record);
        CHECK_EQ(d.swStarted, c.started);
        CHECK_EQ(d.swPending, c.started);
        CHECK_EQ(n.dropSwitchBefore, !c.started);
    }
    {   // inside Cubase's loadPreset the burst always starts
        DevState d; Probe p;
        d.swPending = true; d.inLoad = true; d.swMs = 10000;
        EditNote n = edit(d, 99999, p);
        CHECK(d.swStarted && d.swPending && !n.dropSwitchBefore);
    }
    {   // already started: left alone
        DevState d; Probe p;
        d.swPending = true; d.swStarted = true; d.swMs = 10000;
        EditNote n = edit(d, 99999, p);
        CHECK(d.swStarted && d.swPending && !n.dropSwitchBefore);
    }
    {   // nothing pending: left alone
        DevState d; Probe p;
        EditNote n = edit(d, 99999, p);
        CHECK(!d.swStarted && !d.swPending && !n.dropSwitchBefore);
    }
}

TEST(noteEdit_preBurst)
{
    // the snapshot becomes the before-state of the burst only when it is fresh, exists, and no burst is running yet
    for (bool dirty : { false, true })
        for (bool snap : { false, true })
            for (bool pre : { false, true }) {
                DevState d; Probe p;
                d.dirty = dirty;
                EditNote n = edit(d, 100, p, true, snap, pre);
                CHECK_EQ(n.takePreBurst, !dirty && snap && !pre);
                CHECK(d.dirty);                                         // the edit makes it stale either way
            }
}

TEST(touchDevice_)
{
    DevState d;
    d.dirty = false; d.failed = true; d.lastEventMs = 1;
    touchDevice(d, 777);
    CHECK(d.dirty);
    CHECK(!d.failed);
    CHECK_EQ(d.lastEventMs, uint64_t(777));
}

// ---------------------------------------------------------------------------------------------------------------------
// Switch trigger
// ---------------------------------------------------------------------------------------------------------------------

TEST(restartAnnouncesSwitch_)
{
    CHECK(restartAnnouncesSwitch(0x04));            // kParamValuesChanged
    CHECK(restartAnnouncesSwitch(0x10));            // kParamTitlesChanged
    CHECK(restartAnnouncesSwitch(0x14));
    CHECK(restartAnnouncesSwitch(0x05));
    CHECK(restartAnnouncesSwitch(-1));              // all bits
    CHECK(!restartAnnouncesSwitch(0));
    CHECK(!restartAnnouncesSwitch(0x01));           // kReloadComponent
    CHECK(!restartAnnouncesSwitch(0x02));           // kIoChanged
    CHECK(!restartAnnouncesSwitch(0x08));           // kLatencyChanged
    CHECK(!restartAnnouncesSwitch(0x20));           // kRoutingInfoChanged
    CHECK(!restartAnnouncesSwitch(0x0B));
    CHECK_EQ(kRestartValueOrTitle, uint32_t(0x14));
}

TEST(applySwitchTrigger_arm)
{
    DevState d;
    TriggerResult r = applySwitchTrigger(d, 5000, false, false, true, false);
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(!r.expired);
    CHECK(r.before == BeforeSource::None);          // dirty: the snapshot is stale
    CHECK(d.swPending && !d.swStarted && !d.inLoad);
    CHECK_EQ(d.swMs, uint64_t(5000));
    CHECK_EQ(d.lastEventMs, uint64_t(5000));        // there was none yet
    CHECK(d.dirty);

    DevState c; c.dirty = false; c.lastEventMs = 4000;
    r = applySwitchTrigger(c, 5000, false, true, true, false);
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(r.before == BeforeSource::Snapshot);      // fresh snapshot is the before-state
    CHECK(c.inLoad);
    CHECK_EQ(c.lastEventMs, uint64_t(4000));        // an existing event time stays
    CHECK(c.dirty);                                 // the state is about to change

    DevState e; e.dirty = false;
    r = applySwitchTrigger(e, 5000, false, false, false, false);
    CHECK(r.before == BeforeSource::None);          // no snapshot at all

    DevState f; f.dirty = false; f.lastEventMs = 4000;
    r = applySwitchTrigger(f, 5000, true, true, true, true);
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(r.before == BeforeSource::Exact);         // loadPreset: the exact state at its entry
    CHECK_EQ(f.lastEventMs, uint64_t(5000));        // exact refreshes the event time
    CHECK(!f.swStarted);                            // exact never counts as "burst already running"
}

TEST(applySwitchTrigger_preBurst)
{
    DevState d;
    TriggerResult r = applySwitchTrigger(d, 100, false, false, false, true);
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(d.swStarted);                             // the edits came first: the burst is already running
    DevState e;
    applySwitchTrigger(e, 100, false, false, false, false);
    CHECK(!e.swStarted);
}

TEST(applySwitchTrigger_echo)
{
    DevState d;
    d.ignoreUntilMs = 10000;
    TriggerResult r = applySwitchTrigger(d, 9999, false, false, true, true);     // inside our own restore's window
    CHECK(r.outcome == TriggerOutcome::Echo);
    CHECK(!d.swPending);                            // nothing was touched
    CHECK(d.dirty);
    CHECK_EQ(d.swMs, uint64_t(0));
    CHECK_EQ(d.lastEventMs, uint64_t(0));
    r = applySwitchTrigger(d, 10000, false, false, true, true);                  // at the end: a real trigger
    CHECK(r.outcome == TriggerOutcome::Armed);
    DevState e;
    e.ignoreUntilMs = 10000;
    r = applySwitchTrigger(e, 9999, true, true, true, true);                     // loadPreset (exact) is never an echo
    CHECK(r.outcome == TriggerOutcome::Armed);
}

TEST(applySwitchTrigger_sameBurst)
{
    DevState d;
    applySwitchTrigger(d, 10000, false, false, false, false);
    d.swStarted = true;
    for (uint64_t age : { uint64_t(1), uint64_t(1999), uint64_t(2000) }) {       // up to and including kSwitchExpiryMs: the same burst
        TriggerResult r = applySwitchTrigger(d, 10000 + age, false, false, false, false);
        CHECK(r.outcome == TriggerOutcome::SameBurst);
        CHECK(!r.expired);
        CHECK_EQ(d.swMs, uint64_t(10000));          // a plug-in restarting often does not extend it
        CHECK(d.swStarted);
    }
    TriggerResult r = applySwitchTrigger(d, 12001, false, false, false, false);  // just above: the old one is forgotten, a new one opens
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(r.expired);
    CHECK_EQ(d.swMs, uint64_t(12001));
    CHECK(!d.swStarted);
    // an exact trigger replaces a pending one even inside the window, and does not report an expiry
    DevState e;
    applySwitchTrigger(e, 10000, false, false, false, false);
    r = applySwitchTrigger(e, 10500, true, true, true, false);
    CHECK(r.outcome == TriggerOutcome::Armed);
    CHECK(!r.expired);
    CHECK(r.before == BeforeSource::Exact);
    CHECK_EQ(e.swMs, uint64_t(10500));
    CHECK(e.inLoad);
}

TEST(stepPendingSwitch_)
{
    DevState d;
    CHECK(stepPendingSwitch(d, 5000, true) == PendingStep::NotPending);
    d.swPending = true; d.swMs = 10000;
    CHECK(stepPendingSwitch(d, 10000, false) == PendingStep::Pending);           // fresh
    CHECK(stepPendingSwitch(d, 12000, false) == PendingStep::Pending);           // at kSwitchExpiryMs: still pending
    CHECK(d.swPending);
    CHECK(stepPendingSwitch(d, 12001, false) == PendingStep::Expired);           // just above
    CHECK(!d.swPending);

    DevState e; e.swPending = true; e.swMs = 10000;
    CHECK(stepPendingSwitch(e, 10100, true) == PendingStep::Pending);            // idle but its burst never started: wait
    e.swStarted = true;
    CHECK(stepPendingSwitch(e, 10100, false) == PendingStep::Pending);           // started, History busy: wait
    CHECK(e.swPending);
    CHECK(stepPendingSwitch(e, 10100, true) == PendingStep::Closed);             // started and committed
    CHECK(!e.swPending);

    DevState f; f.swPending = true; f.swStarted = true; f.swMs = 10000;
    CHECK(stepPendingSwitch(f, 12001, true) == PendingStep::Expired);            // expiry wins over closing
}

TEST(loadPresetDone_)
{
    DevState d;
    d.inLoad = true; d.dirty = false; d.swMs = 1; d.lastEventMs = 2;
    loadPresetDone(d, 9000);
    CHECK(!d.inLoad);
    CHECK(d.dirty);
    CHECK_EQ(d.swMs, uint64_t(9000));               // late edits of its burst still count from now
    CHECK_EQ(d.lastEventMs, uint64_t(9000));
}

// ---------------------------------------------------------------------------------------------------------------------
// Groups
// ---------------------------------------------------------------------------------------------------------------------

// isHostLevelInsertTag reads the tag of a live Cubase object through a callable; counts the reads.
static bool hostLevel(bool isInsert, uint32_t tag, int* reads = nullptr)
{
    int n = 0;
    bool res = isHostLevelInsertTag(isInsert, [&] { ++n; return tag; });
    if (reads) *reads = n;
    return res;
}

TEST(tagRules_)
{
    CHECK_EQ(kVstParamTagBase, uint32_t(0x1069));
    CHECK(!isPlugInParamTag(0));
    CHECK(!isPlugInParamTag(0x1002));               // bypass
    CHECK(!isPlugInParamTag(0x100B));               // side-chain
    CHECK(!isPlugInParamTag(0x1068));               // just below
    CHECK(isPlugInParamTag(0x1069));                // at
    CHECK(isPlugInParamTag(0x106A));                // just above
    CHECK(isPlugInParamTag(0xFFFFFFFFu));

    CHECK(hostLevel(true, 0x1002));
    CHECK(hostLevel(true, 0x100B));
    CHECK(hostLevel(true, 0x1068));
    CHECK(!hostLevel(true, 0x1069));
    CHECK(!hostLevel(true, 0x106A));
    CHECK(!hostLevel(false, 0x1002));               // instruments are not filtered here
    CHECK(!hostLevel(false, 0));
    int reads = -1;
    hostLevel(true, 0x1002, &reads);  CHECK_EQ(reads, 1);
    hostLevel(false, 0x1002, &reads); CHECK_EQ(reads, 0);       // the tag of the change is not even read for an instrument
}

// The four reads of a live Cubase object: records which ones were made, in order.
static bool freshChange(int32_t type, int32_t undoIdx, int32_t redoIdx, bool hasChannel, std::string* reads = nullptr)
{
    std::string r;
    bool res = isFreshValueChange([&] { r += 'T'; return type; }, [&] { r += 'U'; return undoIdx; },
                                  [&] { r += 'R'; return redoIdx; }, [&] { r += 'C'; return hasChannel; });
    if (reads) *reads = r;
    return res;
}

TEST(isFreshValueChange_)
{
    CHECK(freshChange(1, -1, -1, true));
    CHECK(!freshChange(0, -1, -1, true));           // not a value change
    CHECK(!freshChange(2, -1, -1, true));
    CHECK(!freshChange(1, 0, -1, true));            // already has an undo ValueState
    CHECK(!freshChange(1, -1, 0, true));            // ... or a redo one
    CHECK(!freshChange(1, -2, -1, true));
    CHECK(!freshChange(1, -1, 7, true));
    CHECK(!freshChange(1, -1, -1, false));          // not bound to a channel
    // the fields of a live Cubase object are read in this order and only as far as the answer needs
    std::string rd;
    freshChange(1, -1, -1, true, &rd);  CHECK_EQ(rd, std::string("TURC"));
    freshChange(0, -1, -1, true, &rd);  CHECK_EQ(rd, std::string("T"));
    freshChange(1, 0, -1, true, &rd);   CHECK_EQ(rd, std::string("TU"));
    freshChange(1, -1, 0, true, &rd);   CHECK_EQ(rd, std::string("TUR"));
    freshChange(1, -1, -1, false, &rd); CHECK_EQ(rd, std::string("TURC"));
}

TEST(announcedSwitch_)
{
    CHECK(announcedSwitch(true, true, 10000, 10000));
    CHECK(announcedSwitch(true, true, 12000, 10000));       // at kSwitchExpiryMs
    CHECK(!announcedSwitch(true, true, 12001, 10000));      // just above
    CHECK(!announcedSwitch(false, true, 10000, 10000));
    CHECK(!announcedSwitch(true, false, 10000, 10000));     // announced but its burst never started
    CHECK(!announcedSwitch(false, false, 10000, 10000));
}

TEST(pickGroupBefore_)
{
    //                           announced swB     pre     carB    carBefore dirty  snap
    CHECK(pickGroupBefore(true,  true,  true,  false, false, true,  true) == BeforeSource::SwitchBefore);   // the exact state of an announced switch wins
    CHECK(pickGroupBefore(true,  true,  false, false, false, true,  false) == BeforeSource::SwitchBefore);
    CHECK(pickGroupBefore(true,  false, true,  false, false, true,  false) == BeforeSource::PreBurst);      // announced without an exact state
    CHECK(pickGroupBefore(false, true,  true,  false, false, true,  false) == BeforeSource::PreBurst);      // not announced: an old swBefore is not used
    CHECK(pickGroupBefore(false, true,  false, false, false, true,  false) == BeforeSource::None);
    // a load candidate waited: its before-state replaces the (possibly half-loaded) pre-burst one, unless an announced switch has its exact state
    CHECK(pickGroupBefore(false, false, true,  true,  true,  true,  true) == BeforeSource::CarrierBefore);
    CHECK(pickGroupBefore(true,  false, true,  true,  true,  true,  true) == BeforeSource::CarrierBefore);
    CHECK(pickGroupBefore(true,  true,  true,  true,  true,  true,  true) == BeforeSource::SwitchBefore);
    CHECK(pickGroupBefore(false, false, false, true,  true,  false, true) == BeforeSource::CarrierBefore);  // even over a fresh snapshot
    CHECK(pickGroupBefore(false, false, true,  true,  false, true,  true) == BeforeSource::PreBurst);       // no candidate before-state
    CHECK(pickGroupBefore(false, false, true,  false, true,  true,  true) == BeforeSource::PreBurst);       // candidate not waiting (carBurst false)
    // the settled snapshot is the last resort, only while it is not stale
    CHECK(pickGroupBefore(false, false, false, false, false, false, true) == BeforeSource::Snapshot);
    CHECK(pickGroupBefore(false, false, false, false, false, true,  true) == BeforeSource::None);
    CHECK(pickGroupBefore(false, false, false, false, false, false, false) == BeforeSource::None);
    CHECK(pickGroupBefore(true,  false, false, false, false, false, true) == BeforeSource::Snapshot);
}

// groupKept reads wholeStateMinParams (an atomic in vsthistory.cpp) through a callable; counts the reads.
static bool kept(bool announced, int members, int minBurst, int* reads = nullptr)
{
    int n = 0;
    bool res = groupKept(announced, members, [&] { ++n; return minBurst; });
    if (reads) *reads = n;
    return res;
}

TEST(groupKept_)
{
    CHECK(kept(true, 0, 2));                        // announced: kept at any size
    CHECK(kept(true, 1, 64));
    CHECK(!kept(false, 0, 2));
    CHECK(!kept(false, 1, 2));                      // just below wholeStateMinParams
    CHECK(kept(false, 2, 2));                       // at
    CHECK(kept(false, 3, 2));                       // above
    CHECK(kept(false, 1, 1));
    CHECK(!kept(false, 63, 64));
    CHECK(kept(false, 64, 64));
    int reads = -1;
    kept(true, 0, 2, &reads);   CHECK_EQ(reads, 0);             // an announced group does not read the setting
    kept(false, 0, 2, &reads);  CHECK_EQ(reads, 1);
}

TEST(startsNewPass_)
{
    CHECK(startsNewPass(0, 1, 0, 0));               // the first call ever
    CHECK(startsNewPass(1, 2, 1, 3));               // the direction changed
    CHECK(startsNewPass(2, 1, 1, 3));
    CHECK(!startsNewPass(1, 1, 1, 3));              // the same pass goes on
    CHECK(!startsNewPass(1, 1, 2, 3));              // just below: one member still to come
    CHECK(startsNewPass(1, 1, 3, 3));               // at: every member was called, this is a new pass
    CHECK(startsNewPass(1, 1, 4, 3));
    CHECK(!startsNewPass(2, 2, 0, 1));
    CHECK(startsNewPass(2, 2, 1, 1));
}

TEST(mergeCheck_)
{
    CHECK(mergeCheckApplies(true, true, false));
    CHECK(!mergeCheckApplies(false, true, false));  // no "after" state yet
    CHECK(!mergeCheckApplies(true, false, false));  // the leader is gone
    CHECK(!mergeCheckApplies(true, true, true));    // undone groups are pinned
    CHECK(!mergedByCubase(-1, -1));
    CHECK(!mergedByCubase(-1, 5));                  // the redo index is still unset
    CHECK(!mergedByCubase(5, 5));                   // unchanged
    CHECK(mergedByCubase(6, 5));                    // Cubase rewrote it: a later burst was merged in
    CHECK(mergedByCubase(4, 5));
    CHECK(mergedByCubase(0, -1));
    CHECK(mergedByCubase(0, 1));
    CHECK(!mergedByCubase(0, 0));
}

TEST(leaderEraseNotEnough_)
{
    CHECK(leaderEraseNotEnough(0, 1));
    CHECK(!leaderEraseNotEnough(1, 1));
    CHECK(leaderEraseNotEnough(1, 2));              // the minimum is above 2: find the others
    CHECK(!leaderEraseNotEnough(2, 2));
    CHECK(!leaderEraseNotEnough(3, 2));
    CHECK(leaderEraseNotEnough(0, 64));
}

// ---------------------------------------------------------------------------------------------------------------------
// Rolling snapshots and periodic work
// ---------------------------------------------------------------------------------------------------------------------

TEST(snapshotRefreshDue_)
{
    DevState d;                                     // dirty, nothing read yet
    CHECK(snapshotRefreshDue(d, false, 1000));
    CHECK(snapshotRefreshDue(d, true, 1000));       // dirty with a stale snapshot
    d.dirty = false;
    CHECK(!snapshotRefreshDue(d, true, 1000));      // clean: nothing to do
    CHECK(snapshotRefreshDue(d, false, 1000));      // clean but no snapshot (e.g. dropped): read it
    d.dirty = true;
    d.carMs = 1;
    CHECK(!snapshotRefreshDue(d, true, 1000));      // a load candidate waits: its read comes first
    d.carMs = 0;
    d.failed = true;
    CHECK(!snapshotRefreshDue(d, true, 1000));      // not retried until the next edit
    d.failed = false;
    d.lastEventMs = 1000;                           // the settle time: 350 ms after the last edit
    CHECK(!snapshotRefreshDue(d, true, 1000));
    CHECK(!snapshotRefreshDue(d, true, 1349));      // just below
    CHECK(snapshotRefreshDue(d, true, 1350));       // at
    CHECK(snapshotRefreshDue(d, true, 1351));       // above
    d.lastEventMs = 0;                              // never had an event: no wait
    CHECK(snapshotRefreshDue(d, true, 1));
    d.retryAtMs = 5000;
    CHECK(!snapshotRefreshDue(d, true, 4999));      // a capture failed recently
    CHECK(snapshotRefreshDue(d, true, 5000));
    CHECK_EQ(kSettleMs, uint64_t(350));
}

TEST(captureRetryAtMs_)
{
    CHECK_EQ(captureRetryAtMs(1000, false), uint64_t(6000));
    CHECK_EQ(captureRetryAtMs(1000, true), uint64_t(61000));
}

TEST(deviceEntryBusy_)
{
    DevState d;
    CHECK(!deviceEntryBusy(d, false, 1000));
    CHECK(deviceEntryBusy(d, true, 1000));          // a group is being filled: always busy
    d.swPending = true;
    CHECK(!deviceEntryBusy(d, false, 1000));        // a pending switch keeps only an insert entry
    d.insert = true;
    CHECK(deviceEntryBusy(d, false, 1000));
    d.swPending = false;
    CHECK(!deviceEntryBusy(d, false, 1000));
    d.inLoad = true; d.swMs = 1000;
    CHECK(deviceEntryBusy(d, false, 1000));
    CHECK(deviceEntryBusy(d, false, 10999));        // just below 10 s of loadPreset
    CHECK(!deviceEntryBusy(d, false, 11000));       // at
    CHECK(!deviceEntryBusy(d, false, 11001));
    d.inLoad = false;
    d.ignoreUntilMs = 20000;
    CHECK(deviceEntryBusy(d, false, 19999));        // inside the echo window of a restore
    CHECK(!deviceEntryBusy(d, false, 20000));
    d.insert = false;
    CHECK(!deviceEntryBusy(d, false, 19999));       // an instrument entry does not care about any of this
}

TEST(periodicWork_)
{
    CHECK(!pumpDue(1000, 1000));
    CHECK(!pumpDue(1099, 1000));                    // just below 100 ms
    CHECK(pumpDue(1100, 1000));                     // at
    CHECK(pumpDue(1101, 1000));
    CHECK(pumpDue(100, 0));
    CHECK(!pumpDue(99, 0));

    CHECK(!sweepDue(2999, 1000));                   // 2 s
    CHECK(sweepDue(3000, 1000));
    CHECK(sweepDue(3001, 1000));
    CHECK(sweepDue(2000, 0));

    CHECK(!scanDue(1999, 1000, true));              // with inserts: every 1 s
    CHECK(scanDue(2000, 1000, true));
    CHECK(scanDue(2001, 1000, true));
    CHECK(!scanDue(3999, 1000, false));             // without: every 3 s
    CHECK(scanDue(4000, 1000, false));
    CHECK(scanDue(4001, 1000, false));
    CHECK(!scanDue(1999, 1000, false));
    CHECK(!scanDue(1000, 1000, true));
}

// ---------------------------------------------------------------------------------------------------------------------
// Load candidates
// ---------------------------------------------------------------------------------------------------------------------

TEST(carrierSignal_ignored)
{
    DevState d;
    d.ignoreUntilMs = 10000; d.carIgnoreUntilMs = 0; d.applyMs = 9000;
    CarrierSignal s = carrierSignal(d, 9999, false, true);
    CHECK(s.ignored && !s.started);
    CHECK_EQ(d.carMs, uint64_t(0));
    CHECK_EQ(d.carIgnoreUntilMs, uint64_t(0));      // only the carrier's own window slides
    s = carrierSignal(d, 10000, false, true);       // at the end of the echo window: looked at
    CHECK(!s.ignored);

    DevState e;
    e.carIgnoreUntilMs = 10000; e.applyMs = 9000;
    s = carrierSignal(e, 9800, false, true);
    CHECK(s.ignored);
    CHECK_EQ(e.carIgnoreUntilMs, uint64_t(10300));  // the restore's late restart events keep the window open
    CHECK_EQ(e.carMs, uint64_t(0));
    s = carrierSignal(e, 10300, false, true);       // at the end of the slid window
    CHECK(!s.ignored);

    DevState f;
    f.carIgnoreUntilMs = 10000; f.applyMs = 0;      // a mute (no apply): the window does not slide
    s = carrierSignal(f, 9800, false, true);
    CHECK(s.ignored);
    CHECK_EQ(f.carIgnoreUntilMs, uint64_t(10000));

    DevState g;
    g.carIgnoreUntilMs = 10000; g.applyMs = 100;    // the slide is bounded by applyMs + kEchoMaxMs
    s = carrierSignal(g, 9900, false, true);
    CHECK(s.ignored);
    CHECK_EQ(g.carIgnoreUntilMs, uint64_t(10100));
}

TEST(carrierSignal_start)
{
    DevState d;
    CarrierSignal s = carrierSignal(d, 5000, false, false);
    CHECK(!s.ignored && s.started);
    CHECK(s.before == BeforeSource::None);          // dirty and nothing read: no before-state
    CHECK_EQ(d.carMs, uint64_t(5000));
    CHECK_EQ(d.carFirstMs, uint64_t(5000));

    s = carrierSignal(d, 5200, false, false);       // a second signal of the same burst only extends it
    CHECK(!s.ignored && !s.started);
    CHECK_EQ(d.carMs, uint64_t(5200));
    CHECK_EQ(d.carFirstMs, uint64_t(5000));

    DevState e;
    s = carrierSignal(e, 100, true, true);
    CHECK(s.started && s.before == BeforeSource::PreBurst);      // the burst's own before-state first
    DevState f; f.dirty = false;
    s = carrierSignal(f, 100, false, true);
    CHECK(s.started && s.before == BeforeSource::Snapshot);      // else the fresh snapshot
    DevState g;
    s = carrierSignal(g, 100, false, true);
    CHECK(s.started && s.before == BeforeSource::None);          // a stale one is no before-state
    DevState h; h.dirty = false;
    s = carrierSignal(h, 100, false, false);
    CHECK(s.started && s.before == BeforeSource::None);
}

TEST(stepCarrierCandidate_)
{
    DevState d;
    CHECK(stepCarrierCandidate(d, 100000) == CarrierStep::Idle);

    d.carMs = 10000; d.carFirstMs = 10000;
    CHECK(stepCarrierCandidate(d, 10000) == CarrierStep::Waiting);       // just announced
    CHECK(stepCarrierCandidate(d, 10349) == CarrierStep::Waiting);       // just below the 350 ms quiet time
    CHECK(stepCarrierCandidate(d, 10350) == CarrierStep::Ready);         // at
    CHECK(stepCarrierCandidate(d, 10351) == CarrierStep::Ready);
    CHECK_EQ(d.carMs, uint64_t(10000));                                  // neither touches it

    // restarts without end: still announcing (quiet for less than 350 ms) but the burst began more than 5 s ago
    DevState g; g.carFirstMs = 10000; g.carMs = 14900;
    CHECK(stepCarrierCandidate(g, 15000) == CarrierStep::Waiting);       // exactly kCarrierMaxWaitMs
    CHECK_EQ(g.carMs, uint64_t(14900));
    CHECK(stepCarrierCandidate(g, 15001) == CarrierStep::GaveUp);        // just above
    CHECK_EQ(g.carMs, uint64_t(0));
    CHECK_EQ(g.carIgnoreUntilMs, uint64_t(15001 + 60000));               // muted for 60 s
    CHECK(stepCarrierCandidate(g, 15002) == CarrierStep::Idle);

    DevState s; s.carFirstMs = 1000; s.carMs = 1000;                     // never finished
    CHECK(stepCarrierCandidate(s, 31000) == CarrierStep::Ready);         // 30000 after: still ready
    CHECK(stepCarrierCandidate(s, 31001) == CarrierStep::Stale);         // just above
    CHECK_EQ(s.carMs, uint64_t(0));
    CHECK_EQ(s.carIgnoreUntilMs, uint64_t(0));                           // stale is not a mute
}

TEST(carrierDeltaTooSmall_)
{
    CHECK(carrierDeltaTooSmall(0));
    CHECK(carrierDeltaTooSmall(1));
    CHECK(carrierDeltaTooSmall(-1));
    CHECK(carrierDeltaTooSmall(511));               // just below 512
    CHECK(carrierDeltaTooSmall(-511));
    CHECK(!carrierDeltaTooSmall(512));              // at: a load
    CHECK(!carrierDeltaTooSmall(-512));
    CHECK(!carrierDeltaTooSmall(513));
    CHECK(!carrierDeltaTooSmall(-513));
    CHECK(!carrierDeltaTooSmall(50000));
    CHECK_EQ(kCarrierMinDeltaBytes, size_t(512));
}

TEST(judgeSecondLook_)
{
    // no first look yet: always look again (and never give up, whatever the age)
    CHECK(judgeSecondLook(false, 0, 1000, 10000, 1) == SecondLook::LookAgain);
    CHECK(judgeSecondLook(false, 0, 1000, 10000, 10000) == SecondLook::LookAgain);
    // a first look that agrees with the second (< 512 B apart) makes the entry
    CHECK(judgeSecondLook(true, 1000, 1000, 10000, 1) == SecondLook::Agree);
    CHECK(judgeSecondLook(true, 1000, 1511, 10000, 1) == SecondLook::Agree);      // just below, bigger
    CHECK(judgeSecondLook(true, 1511, 1000, 10000, 1) == SecondLook::Agree);      // just below, smaller
    CHECK(judgeSecondLook(true, 1000, 1512, 0, 0) == SecondLook::LookAgain);      // at: still moving
    CHECK(judgeSecondLook(true, 1512, 1000, 0, 0) == SecondLook::LookAgain);
    CHECK(judgeSecondLook(true, 1000, 5000, 0, 0) == SecondLook::LookAgain);
    // still moving after kCarrierMaxWaitMs from the first announcement: give up
    CHECK(judgeSecondLook(true, 1000, 5000, 15000, 10000) == SecondLook::LookAgain);   // 5000 ms: at
    CHECK(judgeSecondLook(true, 1000, 5000, 15001, 10000) == SecondLook::GiveUp);      // just above
    CHECK(judgeSecondLook(true, 5000, 1000, 99999, 10000) == SecondLook::GiveUp);
    CHECK(judgeSecondLook(true, 1000, 1000, 99999, 10000) == SecondLook::Agree);       // agreeing is never a give-up
    CHECK(judgeSecondLook(true, 0, 512, 0, 0) == SecondLook::LookAgain);
    CHECK(judgeSecondLook(true, 0, 511, 0, 0) == SecondLook::Agree);
}

TEST(carrierFirstMsOnRearm_)
{
    CHECK_EQ(carrierFirstMsOnRearm(0, 777), uint64_t(777));
    CHECK_EQ(carrierFirstMsOnRearm(5, 777), uint64_t(5));
}

// ---------------------------------------------------------------------------------------------------------------------
// History tracker
// ---------------------------------------------------------------------------------------------------------------------

TEST(quietPeriodElapsed_)
{
    CHECK(!quietPeriodElapsed(1.25, 1.0, 0.25));    // exactly the quiet period: not yet (strictly greater)
    CHECK(quietPeriodElapsed(1.2500001, 1.0, 0.25));
    CHECK(!quietPeriodElapsed(1.2499999, 1.0, 0.25));
    CHECK(quietPeriodElapsed(2.0, 1.0, 0.25));
    CHECK(!quietPeriodElapsed(1.0, 1.0, 0.3));
    CHECK(!quietPeriodElapsed(0.5, 1.0, 0.3));      // a clock that went backwards
    CHECK(quietPeriodElapsed(100.5, 100.0, 0.3));
    CHECK(!quietPeriodElapsed(100.2, 100.0, 0.3));
    CHECK(quietPeriodElapsed(1.0, 1.0, -0.1));
}

// The fields of Cubase's project data are read through callables; reads = "S" (pending struct), "P" (pending size), "G" (staged size).
static bool idleOf(bool pendingStruct, uint64_t pendingSize, uint64_t stagedSize, std::string* reads = nullptr)
{
    std::string r;
    bool res = historyIdle([&] { r += 'S'; return pendingStruct; }, [&] { r += 'P'; return pendingSize; }, [&] { r += 'G'; return stagedSize; });
    if (reads) *reads = r;
    return res;
}
static bool flushOf(uint64_t pendingSize, uint64_t stagedSize, std::string* reads = nullptr)
{
    std::string r;
    bool res = shouldFlushStaged([&] { r += 'P'; return pendingSize; }, [&] { r += 'G'; return stagedSize; });
    if (reads) *reads = r;
    return res;
}

TEST(historyIdle_)
{
    CHECK(idleOf(false, 0, 0));
    CHECK(!idleOf(true, 0, 0));                     // a structural action is pending
    CHECK(!idleOf(false, 1, 0));
    CHECK(!idleOf(false, 0, 1));
    CHECK(!idleOf(true, 1, 1));
    CHECK(!idleOf(false, 5, 7));
    // read in this order, only as far as the answer needs (a field the old code did not read is not read)
    std::string rd;
    idleOf(false, 0, 0, &rd);  CHECK_EQ(rd, std::string("SPG"));
    idleOf(true, 0, 0, &rd);   CHECK_EQ(rd, std::string("S"));
    idleOf(false, 1, 0, &rd);  CHECK_EQ(rd, std::string("SP"));
    idleOf(false, 0, 1, &rd);  CHECK_EQ(rd, std::string("SPG"));
}

TEST(flushAndPrune_)
{
    CHECK(flushOf(0, 1));
    CHECK(!flushOf(0, 0));
    CHECK(!flushOf(1, 1));
    CHECK(!flushOf(1, 0));
    std::string rd;
    flushOf(0, 1, &rd);  CHECK_EQ(rd, std::string("PG"));
    flushOf(1, 1, &rd);  CHECK_EQ(rd, std::string("P"));        // the staged size is read only when pending is empty

    CHECK(demandPrune(true, 0, false));
    CHECK(demandPrune(true, 5, false));
    CHECK(demandPrune(false, 0, true));             // a live staged key waits and nobody is holding a parameter
    CHECK(!demandPrune(false, 1, true));            // a held edit: leave it alone
    CHECK(!demandPrune(false, 0, false));
    CHECK(!demandPrune(false, 3, false));

    CHECK(pruneDeadKeyNow(true, false));
    CHECK(pruneDeadKeyNow(false, true));
    CHECK(pruneDeadKeyNow(true, true));
    CHECK(!pruneDeadKeyNow(false, false));
}

TEST(valueKey_)
{
    ValueKey a{ 1, 2, 0 }, b{ 1, 2, 99 }, c{ 1, 3, 0 }, d{ 2, 2, 0 };
    CHECK(sameKey(a, b));                           // the padding does not count
    CHECK(!sameKey(a, c));
    CHECK(!sameKey(a, d));
    CHECK(containsKey({ c, d, b }, a));
    CHECK(!containsKey({ c, d }, a));
    CHECK(!containsKey({}, a));
    CHECK_EQ(sizeof(ValueKey), size_t(16));
}

TEST(deadStamps_grace)
{
    std::vector<DeadStamp> st;
    int projA = 1, projB = 2;
    ValueKey k1{ 10, 0x1069, 0 }, k2{ 10, 0x106a, 0 };
    CHECK(!recordAndCheckDeadGrace(st, &projA, k1, 5000));       // first sight: recorded, the grace starts
    CHECK_EQ(st.size(), size_t(1));
    CHECK(!recordAndCheckDeadGrace(st, &projA, k1, 5000));       // same instant
    CHECK(!recordAndCheckDeadGrace(st, &projA, k1, 6999));       // just below 2 s
    CHECK(recordAndCheckDeadGrace(st, &projA, k1, 7000));        // at
    CHECK(recordAndCheckDeadGrace(st, &projA, k1, 7001));
    CHECK_EQ(st.size(), size_t(1));                              // looking again does not add stamps
    CHECK(!recordAndCheckDeadGrace(st, &projA, k2, 7000));       // another key has its own grace
    CHECK(!recordAndCheckDeadGrace(st, &projB, k1, 7000));       // and so has another project
    CHECK_EQ(st.size(), size_t(3));
    CHECK_EQ(kDeadKeyGraceMs, uint64_t(2000));
}

TEST(deadStamps_full)
{
    CHECK_EQ(kMaxDeadStamps, size_t(256));                                     // the table bound itself
    std::vector<DeadStamp> st;
    int proj = 1;
    for (int i = 0; i < 255; ++i)
        CHECK(!recordAndCheckDeadGrace(st, &proj, ValueKey{ uint64_t(i), 1, 0 }, 100));
    CHECK_EQ(st.size(), size_t(255));
    CHECK(!recordAndCheckDeadGrace(st, &proj, ValueKey{ 9999, 1, 0 }, 100));   // 255 stamps: room for one more
    CHECK_EQ(st.size(), size_t(256));
    CHECK(recordAndCheckDeadGrace(st, &proj, ValueKey{ 10000, 1, 0 }, 100));   // 256: full, prune at once
    CHECK_EQ(st.size(), size_t(256));                                          // and nothing is recorded
    CHECK(!recordAndCheckDeadGrace(st, &proj, ValueKey{ 5, 1, 0 }, 100));      // a key that has a stamp still gets its grace
    CHECK(recordAndCheckDeadGrace(st, &proj, ValueKey{ 5, 1, 0 }, 2100));
}

TEST(deadStamps_remove)
{
    std::vector<DeadStamp> st;
    int projA = 1, projB = 2;
    ValueKey k1{ 1, 1, 0 }, k2{ 2, 1, 0 };
    recordAndCheckDeadGrace(st, &projA, k1, 1);
    recordAndCheckDeadGrace(st, &projA, k2, 1);
    recordAndCheckDeadGrace(st, &projB, k1, 1);
    recordAndCheckDeadGrace(st, &projB, k2, 1);
    removeDeadStamp(st, &projA, k1);                                           // exactly one (project, key)
    CHECK_EQ(st.size(), size_t(3));
    CHECK(!recordAndCheckDeadGrace(st, &projA, k1, 5000));                     // it starts over
    removeDeadStamp(st, &projA, ValueKey{ 77, 1, 0 });                         // an unknown key: nothing happens
    CHECK_EQ(st.size(), size_t(4));
    clearDeadStampsForProject(st, &projA);                                     // every key of one project
    CHECK_EQ(st.size(), size_t(2));
    for (const auto& s : st) CHECK(s.pd == &projB);
    clearDeadStampsForProject(st, &projA);
    CHECK_EQ(st.size(), size_t(2));
    clearDeadStampsForProject(st, &projB);
    CHECK(st.empty());
}

TEST(deadStamps_returned)
{
    std::vector<DeadStamp> st;
    int projA = 1, projB = 2;
    ValueKey k1{ 1, 1, 0 }, k2{ 2, 1, 0 }, k3{ 3, 1, 0 }, k4{ 4, 1, 0 };
    for (const ValueKey& k : { k1, k2, k3, k4 }) recordAndCheckDeadGrace(st, &projA, k, 1);
    recordAndCheckDeadGrace(st, &projB, k1, 1);
    // k1 is still dead in pending, k2 still dead in staged, k3 and k4 came back (or disappeared)
    dropReturnedDeadStamps(st, &projA, { k1 }, { k2 });
    CHECK_EQ(st.size(), size_t(3));
    int a = 0, b = 0;
    for (const auto& s : st) {
        if (s.pd == &projA) { ++a; CHECK(sameKey(s.key, k1) || sameKey(s.key, k2)); }
        if (s.pd == &projB) ++b;
    }
    CHECK_EQ(a, 2);
    CHECK_EQ(b, 1);                                                            // another project's stamps are not touched
    dropReturnedDeadStamps(st, &projA, {}, {});
    CHECK_EQ(st.size(), size_t(1));
    dropReturnedDeadStamps(st, &projA, {}, {});
    CHECK_EQ(st.size(), size_t(1));
}

// ---------------------------------------------------------------------------------------------------------------------
// Whole sequences (the behaviours B5 / B10 as the hooks drive them)
// ---------------------------------------------------------------------------------------------------------------------

TEST(sequence_announcedPresetSwitch)
{
    DevState d; Probe p;
    d.dirty = false;                                                // a settled snapshot exists
    // the plug-in announces the switch, then edits follow within 300 ms
    TriggerResult t = applySwitchTrigger(d, 10000, false, false, true, false);
    CHECK(t.outcome == TriggerOutcome::Armed);
    CHECK(t.before == BeforeSource::Snapshot);
    CHECK(!d.swStarted);
    CHECK(edit(d, 10200, p).record);
    CHECK(d.swStarted && d.swPending);
    // Cubase's commit opens a group of this device: the exact before-state of the announced switch
    bool announced = announcedSwitch(d.swPending, d.swStarted, 10300, d.swMs);
    CHECK(announced);
    CHECK(pickGroupBefore(announced, true, false, false, false, d.dirty, true) == BeforeSource::SwitchBefore);
    CHECK(kept(announced, 1, 2));                                   // kept even with a single changed parameter
    // History goes idle: the pending switch closes
    CHECK(stepPendingSwitch(d, 10400, true) == PendingStep::Closed);
}

TEST(sequence_unannouncedBurst)
{
    DevState d; Probe p;
    d.dirty = false;
    EditNote n = edit(d, 10000, p, true, true, false);              // the first edit of a burst takes the snapshot as its before-state
    CHECK(n.record && n.takePreBurst);
    n = edit(d, 10010, p, true, true, true);
    CHECK(!n.takePreBurst);                                         // later edits of the same burst do not
    bool announced = announcedSwitch(d.swPending, d.swStarted, 10020, d.swMs);
    CHECK(!announced);
    CHECK(pickGroupBefore(announced, false, true, false, false, d.dirty, true) == BeforeSource::PreBurst);
    CHECK(!kept(announced, 1, 2));                                  // one knob: stock value replay
    CHECK(kept(announced, 2, 2));                                   // two or more parameters: a preset switch
}

TEST(sequence_undoThenEcho)
{
    DevState d; Probe p;
    markRestored(d, 20000, 3 * MiB, { { 0x1069, 0.5f } });          // Undo put a state back; 3 MiB: window 500 + 1500 ms
    CHECK_EQ(d.ignoreUntilMs, uint64_t(22000));
    p.tag = 0x1069; p.norm = 0.5f;
    CHECK(!edit(d, 20100, p).record);                               // the plug-in re-sends it: echo
    CHECK(applySwitchTrigger(d, 20200, false, false, true, false).outcome == TriggerOutcome::Echo);   // so is its restart event
    CHECK(carrierSignal(d, 20200, false, true).ignored);
    p.norm = 0.9f;
    CHECK(edit(d, 20300, p).record);                                // the user's own edit is recorded
    CHECK(!snapshotRefreshDue(d, true, 20300));                     // it made the snapshot stale: re-read only after the settle time
    CHECK(!snapshotRefreshDue(d, true, 20300 + 349));
    CHECK(snapshotRefreshDue(d, true, 20300 + 350));
}

TEST(sequence_loadCandidate)
{
    DevState d;
    d.dirty = false;
    CarrierSignal s = carrierSignal(d, 100000, false, true);
    CHECK(s.started && s.before == BeforeSource::Snapshot);
    CHECK(stepCarrierCandidate(d, 100200) == CarrierStep::Waiting);
    s = carrierSignal(d, 100300, false, true);                      // more announcements extend the burst
    CHECK(!s.started);
    CHECK(stepCarrierCandidate(d, 100600) == CarrierStep::Waiting);
    CHECK(stepCarrierCandidate(d, 100650) == CarrierStep::Ready);
    CHECK(!carrierDeltaTooSmall(40000 - 100));                      // a real load moves the state by tens of KB
    CHECK(judgeSecondLook(false, 0, 40000, 100650, 100000) == SecondLook::LookAgain);
    CHECK(judgeSecondLook(true, 40000, 40100, 101000, 100000) == SecondLook::Agree);
}

// ---------------------------------------------------------------------------------------------------------------------

int main()
{
    for (const Test& t : tests()) {
        ++g_tests;
        g_failAtTestStart = g_fail;
        t.fn();
        if (g_fail != g_failAtTestStart) {
            ++g_testsFailed;
            std::printf("  ^ in test %s\n", t.name);
        }
    }
    std::printf("vst-history-selftest: %d tests, %d checks, %d failed\n", g_tests, g_checks, g_fail);
    return (g_fail == 0 && g_checks > 0) ? 0 : 1;
}
