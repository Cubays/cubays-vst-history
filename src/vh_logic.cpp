// vst-history decision logic, see vh_logic.h. Standard library only.
#include "vh_logic.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace vhlogic {

namespace {
// Kontakt 7, Kontakt 8: class ids "VSTNiK7kontakt 7" / "VSTNiK8kontakt 8" (only 8 measured)
const char* const kDefaultCarrierPlugins[] = { "5653544e694b37", "5653544e694b38" };
}

// ---------------------------------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------------------------------

std::string lowerTrim(std::string s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '"')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '"' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    s = s.substr(b, e - b);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool parseEnabled(const std::string& raw)
{
    std::string t = lowerTrim(raw);
    return !(t == "false" || t == "0" || t == "off" || t == "no");
}

std::vector<std::string> splitClassList(const std::string& raw)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : raw + ",") {
        if (c == ',' || c == ';' || c == ' ' || c == '\n') {
            std::string t = lowerTrim(cur);
            if (!t.empty()) out.push_back(t);
            cur.clear();
        } else cur.push_back(c);
    }
    return out;
}

int parseMinBurst(const std::string& raw)
{
    int minBurst = kDefaultMinBurstChanges;
    long n = std::strtol(raw.c_str(), nullptr, 10);
    if (n >= kMinBurstChangesMin && n <= kMinBurstChangesMax) minBurst = static_cast<int>(n);
    return minBurst;
}

size_t sizeSetting(const SettingReader& read, const char* keyBytes, const char* keyMb, size_t def)
{
    std::string v;
    if (keyBytes && read(keyBytes, v)) {
        unsigned long long n = std::strtoull(v.c_str(), nullptr, 10);
        if (n > 0) return static_cast<size_t>(n);
    }
    if (keyMb && read(keyMb, v)) {
        unsigned long long n = std::strtoull(v.c_str(), nullptr, 10);
        if (n > 0) return static_cast<size_t>(n) << 20;
    }
    return def;
}

Settings parseSettings(const SettingReader& read)
{
    Settings s;
    std::string v;
    if (read("wholePresetUndo", v)) s.enabled = parseEnabled(v);
    if (read("wholePresetUndoInserts", v)) s.insertsEnabled = parseEnabled(v);
    if (read("optOutPlugins", v)) s.optOut = splitClassList(v);
    if (read("loadUndo", v)) s.carrierEnabled = parseEnabled(v);
    if (read("loadUndoPlugins", v)) {               // file only; present = replaces the default list (empty = none)
        s.carrierList = splitClassList(v);
    } else {
        for (const char* d : kDefaultCarrierPlugins) s.carrierList.push_back(d);
    }
    if (read("wholeStateMinParams", v)) s.minBurst = parseMinBurst(v);
    s.capState = sizeSetting(read, "capStateBytes", "capStateMB", kDefaultCapStateBytes);
    s.capTotal = sizeSetting(read, "capTotalBytes", "capTotalMB", kDefaultCapTotalBytes);
    return s;
}

// ---------------------------------------------------------------------------------------------------------------------
// Opt-out and carrier class lists
// ---------------------------------------------------------------------------------------------------------------------

bool classMatchesAny(const std::vector<std::string>& fragments, const std::string& clsLower)
{
    for (const auto& o : fragments)
        if (!o.empty() && clsLower.find(o) != std::string::npos) return true;
    return false;
}

std::string classIdFromNodeName(const std::wstring& name)
{
    std::string s;
    for (wchar_t c : name) {
        if (c == L'-' || s.size() >= 32) break;
        s.push_back(static_cast<char>(c < 128 ? c : '?'));
    }
    return s;
}

// ---------------------------------------------------------------------------------------------------------------------
// Memory caps
// ---------------------------------------------------------------------------------------------------------------------

bool overCapAtLoad(bool haveDevEntry, size_t lastBytes, bool haveOverCapRecord, size_t overCapRecordBytes, size_t capState)
{
    bool overCap = haveDevEntry && lastBytes > capState;
    if (haveOverCapRecord && !overCap) overCap = overCapRecordBytes > capState;
    return overCap;
}

// ---------------------------------------------------------------------------------------------------------------------
// Echo window
// ---------------------------------------------------------------------------------------------------------------------

bool isEchoValue(float current, float restored)
{
    return std::fabs(current - restored) < 1e-5f;
}

uint64_t echoWindowMs(uint64_t stateBytes)
{
    return kApplyIgnoreMs + std::min<uint64_t>(kEchoMaxExtraMs, stateBytes * kEchoPerMBms / (1u << 20));
}

uint64_t slideEchoWindow(uint64_t untilMs, uint64_t applyMs, uint64_t now)
{
    uint64_t slid = std::max(untilMs, now + kEchoSlideMs);
    return std::min(slid, std::max(untilMs, applyMs + kEchoMaxMs));
}

void markRestored(DevState& d, uint64_t now, uint64_t stateBytes, std::unordered_map<uint32_t, float>&& restored)
{
    d.dirty = false;
    d.failed = false;
    d.swPending = false;
    d.lastEventMs = now;
    uint64_t echoMs = echoWindowMs(stateBytes);
    d.applyMs = d.lastEventMs;
    d.ignoreUntilMs = d.lastEventMs + echoMs;
    d.carIgnoreUntilMs = d.lastEventMs + std::max<uint64_t>(kCarrierApplyIgnoreMs, echoMs);
    d.carMs = 0;
    d.echoLogged = false;
    d.restored = std::move(restored);
}

// ---------------------------------------------------------------------------------------------------------------------
// Switch trigger and pending switches
// ---------------------------------------------------------------------------------------------------------------------

TriggerResult applySwitchTrigger(DevState& d, uint64_t now, bool exact, bool loading, bool haveSnap, bool havePreBurst)
{
    TriggerResult r{ TriggerOutcome::Armed, false, BeforeSource::None };
    if (!exact && inEchoWindow(now, d.ignoreUntilMs)) {     // echo of our own apply
        r.outcome = TriggerOutcome::Echo;
        return r;
    }
    if (d.swPending && now - d.swMs > kSwitchExpiryMs) {
        d.swPending = false;
        r.expired = true;
    }
    if (d.swPending && !exact) {                            // same burst (a plug-in restarting often does not extend it)
        r.outcome = TriggerOutcome::SameBurst;
        return r;
    }
    d.swPending = true;
    d.swStarted = false;
    d.inLoad = loading;
    d.swMs = now;
    r.before = exact ? BeforeSource::Exact : ((haveSnap && !d.dirty) ? BeforeSource::Snapshot : BeforeSource::None);
    if (!exact && havePreBurst) d.swStarted = true;         // edits first, announcement after: the burst is already running (its before-state is `preBurst`)
    if (!d.lastEventMs || exact) d.lastEventMs = now;
    d.dirty = true;
    return r;
}

PendingStep stepPendingSwitch(DevState& d, uint64_t now, bool historyIdle)
{
    if (!d.swPending) return PendingStep::NotPending;
    if (now - d.swMs > kSwitchExpiryMs) { d.swPending = false; return PendingStep::Expired; }
    if (d.swStarted && historyIdle) { d.swPending = false; return PendingStep::Closed; }
    return PendingStep::Pending;
}

// ---------------------------------------------------------------------------------------------------------------------
// Groups
// ---------------------------------------------------------------------------------------------------------------------

BeforeSource pickGroupBefore(bool announced, bool haveSwBefore, bool havePreBurst, bool carBurst, bool haveCarBefore, bool dirty, bool haveSnap)
{
    BeforeSource src = (announced && haveSwBefore) ? BeforeSource::SwitchBefore
                                                   : (havePreBurst ? BeforeSource::PreBurst : BeforeSource::None);
    // the first look of the candidate may have published a half-loaded state as the snapshot: the state before the load is the
    // candidate's before-state (fresh at the plug-in's announcement), unless the exact one of an announced switch exists
    if (carBurst && haveCarBefore && !(announced && haveSwBefore)) src = BeforeSource::CarrierBefore;
    if (src == BeforeSource::None && !dirty && haveSnap) src = BeforeSource::Snapshot;
    return src;
}

// ---------------------------------------------------------------------------------------------------------------------
// Rolling snapshots
// ---------------------------------------------------------------------------------------------------------------------

bool snapshotRefreshDue(const DevState& d, bool haveSnap, uint64_t now)
{
    if (!d.dirty && haveSnap) return false;
    if (d.carMs) return false;                      // a load candidate waits: its read comes first
    if (d.failed) return false;                     // not retried until the instrument is edited again
    if (d.lastEventMs != 0 && now - d.lastEventMs < kSettleMs) return false;
    if (now < d.retryAtMs) return false;
    return true;
}

bool deviceEntryBusy(const DevState& d, bool hasCurGroup, uint64_t now)
{
    return hasCurGroup || (d.insert && (d.swPending || (d.inLoad && now - d.swMs < kInLoadBusyMs) || now < d.ignoreUntilMs));
}

// ---------------------------------------------------------------------------------------------------------------------
// Load candidates
// ---------------------------------------------------------------------------------------------------------------------

CarrierSignal carrierSignal(DevState& d, uint64_t now, bool havePreBurst, bool haveSnap)
{
    CarrierSignal r{ false, false, BeforeSource::None };
    if (inEchoWindow(now, d.ignoreUntilMs) || inEchoWindow(now, d.carIgnoreUntilMs)) {
        if (inEchoWindow(now, d.carIgnoreUntilMs) && d.applyMs)       // restart events of the restore keep coming: the window stays open (bounded)
            d.carIgnoreUntilMs = slideEchoWindow(d.carIgnoreUntilMs, d.applyMs, now);
        r.ignored = true;
        return r;
    }
    if (!d.carMs) {
        r.started = true;
        r.before = havePreBurst ? BeforeSource::PreBurst : ((haveSnap && !d.dirty) ? BeforeSource::Snapshot : BeforeSource::None);
        d.carFirstMs = now;
    }
    d.carMs = now;
    return r;
}

CarrierStep stepCarrierCandidate(DevState& d, uint64_t now)
{
    if (!d.carMs) return CarrierStep::Idle;
    bool announcing = now - d.carMs < kSettleMs;
    if (announcing && now - d.carFirstMs > kCarrierMaxWaitMs) {      // restarts without end: not a load
        d.carMs = 0;
        d.carIgnoreUntilMs = now + kCarrierMuteMs;
        return CarrierStep::GaveUp;
    }
    if (now - d.carMs > kCarrierStaleMs) { d.carMs = 0; return CarrierStep::Stale; }
    return announcing ? CarrierStep::Waiting : CarrierStep::Ready;
}

SecondLook judgeSecondLook(bool haveFirstLook, long long sizeFirst, long long sizeAfter, uint64_t now, uint64_t firstMs)
{
    long long sf = haveFirstLook ? sizeFirst : 0;
    long long sa = sizeAfter;
    if (!haveFirstLook || sa - sf >= static_cast<long long>(kCarrierMinDeltaBytes) || sf - sa >= static_cast<long long>(kCarrierMinDeltaBytes)) {
        if (haveFirstLook && now - firstMs > kCarrierMaxWaitMs) return SecondLook::GiveUp;
        return SecondLook::LookAgain;
    }
    return SecondLook::Agree;
}

// ---------------------------------------------------------------------------------------------------------------------
// History tracker keys
// ---------------------------------------------------------------------------------------------------------------------

bool containsKey(const std::vector<ValueKey>& list, const ValueKey& key)
{
    for (const auto& k : list) {
        if (sameKey(k, key))
            return true;
    }
    return false;
}

void clearDeadStampsForProject(std::vector<DeadStamp>& stamps, const void* pd)
{
    size_t w = 0;
    for (size_t r = 0; r < stamps.size(); ++r) {
        if (stamps[r].pd != pd)
            stamps[w++] = stamps[r];
    }
    stamps.resize(w);
}

void removeDeadStamp(std::vector<DeadStamp>& stamps, const void* pd, const ValueKey& key)
{
    size_t w = 0;
    for (size_t r = 0; r < stamps.size(); ++r) {
        if (stamps[r].pd != pd || !sameKey(stamps[r].key, key))
            stamps[w++] = stamps[r];
    }
    stamps.resize(w);
}

bool recordAndCheckDeadGrace(std::vector<DeadStamp>& stamps, const void* pd, const ValueKey& key, uint64_t nowMs)
{
    for (const auto& s : stamps) {
        if (s.pd == pd && sameKey(s.key, key))
            return (nowMs - s.firstDeadMs) >= kDeadKeyGraceMs;
    }
    if (stamps.size() >= kMaxDeadStamps)
        return true; // bounded table overflow: prune immediately
    stamps.push_back({ pd, key, nowMs });
    return false;
}

void dropReturnedDeadStamps(std::vector<DeadStamp>& stamps, const void* pd, const std::vector<ValueKey>& deadPending, const std::vector<ValueKey>& deadStaged)
{
    size_t w = 0;
    for (size_t r = 0; r < stamps.size(); ++r) {
        const auto& s = stamps[r];
        if (s.pd != pd || containsKey(deadPending, s.key) || containsKey(deadStaged, s.key))
            stamps[w++] = s;
    }
    stamps.resize(w);
}

} // namespace vhlogic
