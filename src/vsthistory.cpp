// vst-history: restores MixConsole History recording for VST instruments (track + F11 rack)
// and whole-preset Undo / Redo for preset switches on instruments and insert effects (VST3/VST2),
// plus MixConsole History entries for Kontakt-style silent loads.
//
// Consumes Cubays core services "cubays.exp.plugins" v1 and "cubays.exp.mixer_history" v1 only
// (zero direct Cubase touchpoints, zero VST3 SDK headers). Decision logic lives in vh_logic.*.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cubays/cubays.h>
#include <cubays/service_mixer_history.h>
#include <cubays/service_plugins.h>
#include "vh_logic.h"

namespace vl = vhlogic;

namespace {

using vl::kSettleMs;
using vl::kDefaultCapStateBytes;
using vl::kDefaultCapTotalBytes;
using vl::kCarrierMaxWaitMs;
using vl::kCarrierMuteMs;
using vl::kCarrierMinDeltaBytes;
using vl::kScanInsertsEveryMs;
using vl::ValueKey;
using vl::DeadStamp;
using vl::lowerTrim;

const CuHost*            g_H  = nullptr;
const CuPluginsApi*      g_pl = nullptr;
const CuMixerHistoryApi* g_mh = nullptr;
int                      g_plToken   = 0;
int                      g_mhToken   = 0;
int                      g_hostToken = 0;

std::atomic<bool>  g_active{ false };
std::atomic<DWORD> g_uiThread{ 0 };

bool               g_carrierOk = true;   // turned off for the session on carrier construct/commit fault or no-channel
bool               g_applying  = false;  // UI thread: inside writeState (echo suppression)
uint32_t           g_lastCarrierTag = 0;

std::vector<DeadStamp>& g_deadStamps = *new std::vector<DeadStamp>;   // UI thread only, never destroyed
std::vector<uint64_t>&  g_armedLoads = *new std::vector<uint64_t>;    // UI thread only: armed loadPreset stack

std::atomic<size_t> g_liveBytes{ 0 };

struct StateBlob {
    std::vector<uint8_t> comp, ctrl;
    uint64_t    instanceToken = 0;
    uint64_t    devId = 0;
    std::string cls;
    std::string presetNameUtf8;
    bool        hasName = false;
    double      readMs = 0.0;
    size_t      accounted = 0;

    size_t bytes() const { return comp.capacity() + ctrl.capacity(); }
    void seal()
    {
        comp.shrink_to_fit();
        ctrl.shrink_to_fit();
        accounted = bytes();
        g_liveBytes.fetch_add(accounted);
    }
    ~StateBlob() { g_liveBytes.fetch_sub(accounted); }
};
using BlobPtr = std::shared_ptr<StateBlob>;

struct Group {
    uint64_t        devId = 0;
    BlobPtr         before, after;
    bool            announced = false;
    CuMixerChangeId leader = 0;
    int             leaderRedoIdx = -1;
    int             members = 0;
    int             calls = 0;
    int             lastDir = 0;
    bool            undone = false;
    bool            retitle = false;
    bool            carBurst = false;
};
using GroupPtr = std::shared_ptr<Group>;

struct DevInfo : vl::DevState {
    BlobPtr              snap;
    BlobPtr              preBurst;
    BlobPtr              swBefore;
    BlobPtr              carBefore;
    BlobPtr              carRead;
    GroupPtr             curGroup;
    std::weak_ptr<Group> latest;
    std::string          cls;
};

inline BlobPtr beforeOf(vl::BeforeSource src, const DevInfo& d, const BlobPtr& exact = BlobPtr())
{
    switch (src) {
    case vl::BeforeSource::Exact:         return exact;
    case vl::BeforeSource::Snapshot:      return d.snap;
    case vl::BeforeSource::SwitchBefore:  return d.swBefore;
    case vl::BeforeSource::PreBurst:      return d.preBurst;
    case vl::BeforeSource::CarrierBefore: return d.carBefore;
    case vl::BeforeSource::None:          break;
    }
    return BlobPtr();
}

std::mutex&                                    g_mx          = *new std::mutex;
std::unordered_map<uint64_t, DevInfo>&         g_devs        = *new std::unordered_map<uint64_t, DevInfo>;
std::unordered_map<CuMixerChangeId, GroupPtr>& g_changes     = *new std::unordered_map<CuMixerChangeId, GroupPtr>;
std::vector<GroupPtr>&                         g_groups      = *new std::vector<GroupPtr>;
std::vector<uint64_t>&                         g_groupDevs   = *new std::vector<uint64_t>;
std::unordered_map<uint64_t, size_t>&          g_overCapIns  = *new std::unordered_map<uint64_t, size_t>;
std::unordered_set<uint64_t>&                  g_seenInserts = *new std::unordered_set<uint64_t>;

std::atomic<bool>        g_enabled{ true };
std::atomic<bool>        g_insertsEnabled{ true };
std::atomic<int>         g_minBurst{ vl::kDefaultMinBurstChanges };
bool                     g_anyPending = false;
std::vector<std::string> g_optOut;
std::atomic<bool>        g_carrierEnabled{ true };
std::vector<std::string> g_carrierList;
uint64_t                 g_lastSweepMs = 0;
size_t                   g_capState = kDefaultCapStateBytes;
size_t                   g_capTotal = kDefaultCapTotalBytes;
uint64_t                 g_settingsReadMs = 0;
uint64_t                 g_lastPumpMs = 0;
uint64_t                 g_lastScanMs = 0;

inline bool onUiThread()
{
    DWORD ui = g_uiThread.load(std::memory_order_acquire);
    return ui != 0 && ui == GetCurrentThreadId();
}

inline bool isActiveDeviceKind(const CuPluginDeviceInfo& info)
{
    if (info.kind == CU_PDEV_TRACK_INSTRUMENT || info.kind == CU_PDEV_INSERT) return true;
    if (info.kind == CU_PDEV_RACK_INSTRUMENT) return info.rackOutputActive != 0;
    return false;
}

inline bool describeDevice(CuDeviceId id, CuPluginDeviceInfo& out)
{
    out = {};
    out.structSize = sizeof(CuPluginDeviceInfo);
    return g_pl && g_pl->describe(id, &out) != 0;
}

inline bool isUnboundRackDevice(CuDeviceId id)
{
    CuPluginDeviceInfo info{};
    return describeDevice(id, info) && info.kind == CU_PDEV_RACK_INSTRUMENT && info.rackOutputActive == 0;
}

inline const char* carrierSuffixUtf8()
{
    bool zh = CU_HOST_HAS_FN(g_H, uiLanguage) && g_H->uiLanguage() && std::strcmp(g_H->uiLanguage(), "zh") == 0;
    return zh ? "\xE9\x9F\xB3\xE8\x89\xB2\xE5\x8F\x98\xE6\x9B\xB4" : "Sound change";
}

bool readSetting(const char* key, std::string& out)
{
    char buf[512] = {};
    int n = g_H->settingGet(g_H, key, buf, sizeof buf);
    if (n < 0) return false;
    out = buf;
    return true;
}

void refreshSettings(uint64_t now, uint64_t maxAgeMs)
{
    if (!vl::settingsDue(g_settingsReadMs, now, maxAgeMs)) return;
    g_settingsReadMs = now;
    vl::Settings s = vl::parseSettings(readSetting);
    bool en = s.enabled;
    bool insEn = s.insertsEnabled;
    if (insEn != g_insertsEnabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: whole-preset Undo for insert effects %s (settings)", insEn ? "on" : "off");
    g_insertsEnabled.store(insEn);
    std::vector<std::string> opt = std::move(s.optOut);
    bool carEn = s.carrierEnabled;
    if (carEn != g_carrierEnabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: History entries for plug-in loads %s (settings)", carEn ? "on" : "off");
    g_carrierEnabled.store(carEn);
    std::vector<std::string> car = std::move(s.carrierList);
    if (car != g_carrierList)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: %zu plug-in class id fragment%s get a History entry for loads",
                 car.size(), car.size() == 1 ? "" : "s");
    g_carrierList = std::move(car);
    int minBurst = s.minBurst;
    if (minBurst != g_minBurst.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: an unannounced burst needs %d parameter changes to carry a whole state", minBurst);
    g_minBurst.store(minBurst);
    size_t cs = s.capState;
    size_t ct = s.capTotal;
    if (cs != g_capState || ct != g_capTotal)
        g_H->log(g_H, CU_LOG_INFO, "preset undo caps: %zu B per state, %zu B total", cs, ct);
    if (en != g_enabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: whole-preset Undo %s (settings)", en ? "on" : "off");
    if (opt != g_optOut)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: opt-out list has %zu entr%s", opt.size(), opt.size() == 1 ? "y" : "ies");
    g_capState = cs;
    g_capTotal = ct;
    g_optOut = std::move(opt);
    g_enabled.store(en);
}

bool classOptedOut(const std::string& clsLower) { return vl::classMatchesAny(g_optOut, clsLower); }
bool classGetsCarrier(const std::string& clsLower) { return vl::classMatchesAny(g_carrierList, clsLower); }

bool wholeStateAllowedCls(const std::string& cls, bool insert = false)
{
    return vl::wholeStateAllowed([] { return g_enabled.load(); }, [] { return g_insertsEnabled.load(); }, insert, g_optOut,
                                 [&cls] { return lowerTrim(cls); });
}

bool wholeStateAllowedId(CuDeviceId id, bool insert = false)
{
    return vl::wholeStateAllowed([] { return g_enabled.load(); }, [] { return g_insertsEnabled.load(); }, insert, g_optOut,
                                 [id] {
                                     CuPluginDeviceInfo info{};
                                     return describeDevice(id, info) ? lowerTrim(info.classId) : std::string();
                                 });
}

bool makeRoomLocked(size_t need)
{
    auto fits = [&] { return vl::fitsUnderTotalCap(g_liveBytes.load(), need, g_capTotal); };
    for (size_t i = 0; !fits() && i < g_groups.size(); ++i) {
        Group& g = *g_groups[i];
        if (!vl::groupFreesMemory(g.undone, g.before != nullptr, g.after != nullptr,
                                  [&g] { return g.before.use_count(); }, [&g] { return g.after.use_count(); })) continue;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: total cap %zu B reached (%zu B live), dropping states of the oldest entry (dev %llx)",
                 g_capTotal, g_liveBytes.load(), static_cast<unsigned long long>(g.devId));
        g.before.reset();
        g.after.reset();
    }
    while (!fits()) {
        DevInfo* big = nullptr;
        vl::SnapshotPicker picker;
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (picker.offer(d.snap != nullptr, d.snap ? d.snap.use_count() : 0, [&d] { return d.snap->bytes(); })) big = &d;
        }
        if (!big) break;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: total cap reached, dropping a %zu B snapshot", big->snap->bytes());
        big->snap.reset();
        big->failed = true;
        big->dirty = true;
    }
    return fits();
}

bool makeRoom(size_t need)
{
    std::lock_guard<std::mutex> lk(g_mx);
    return makeRoomLocked(need);
}

struct ReadSinkCtx {
    uint64_t id = 0;
    BlobPtr  blob;
};

int onReadStateSink(void* user, const CuPluginStateView* view)
{
    auto* ctx = static_cast<ReadSinkCtx*>(user);
    size_t total = view->compSize + view->ctrlSize;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_overCapIns.empty()) g_overCapIns.erase(ctx->id);
    }
    if (!makeRoom(vl::roomNeeded(total)))
        return 1;   // CU_PSTATE_REJECTED: total cap could not fit this state

    auto b = std::make_shared<StateBlob>();
    if (view->compSize > 0 && view->compData) {
        const auto* p = static_cast<const uint8_t*>(view->compData);
        b->comp.assign(p, p + view->compSize);
    }
    if (view->ctrlSize > 0 && view->ctrlData) {
        const auto* p = static_cast<const uint8_t*>(view->ctrlData);
        b->ctrl.assign(p, p + view->ctrlSize);
    }
    b->instanceToken = view->instanceToken;
    b->devId = ctx->id;
    b->cls = view->classId;
    b->hasName = view->hasPresetName != 0;
    if (b->hasName && view->presetNameUtf8) b->presetNameUtf8 = view->presetNameUtf8;
    b->readMs = view->readMs;
    b->seal();
    ctx->blob = std::move(b);
    return 0;
}

BlobPtr captureState(CuDeviceId id, bool* tooBig)
{
    if (tooBig) *tooBig = false;
    CuPluginStateMeta meta{};
    meta.structSize = sizeof(CuPluginStateMeta);
    ReadSinkCtx ctx{ id, nullptr };
    int rc = g_pl->readState(id, g_capState, &onReadStateSink, &ctx, &meta);

    size_t total = meta.compSize + meta.ctrlSize;
    if (rc == CU_PSTATE_OK || rc == CU_PSTATE_TOO_BIG || rc == CU_PSTATE_REJECTED) {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it != g_devs.end()) it->second.lastBytes = total;
    }

    if (rc == CU_PSTATE_TOO_BIG) {
        if (tooBig) *tooBig = true;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (vl::overCapTableFull(g_overCapIns.size())) g_overCapIns.clear();
            g_overCapIns[id] = total;
        }
        g_H->log(g_H, CU_LOG_INFO, "preset undo: state of dev %llx is %zu B, over the per-state cap %zu B: no whole-state Undo for it until a later read of it fits the cap",
                 static_cast<unsigned long long>(id), total, g_capState);
        return nullptr;
    }
    if (rc == CU_PSTATE_REJECTED) {
        if (tooBig) *tooBig = true;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: state of dev %llx (%zu B) does not fit under the total cap %zu B",
                 static_cast<unsigned long long>(id), total, g_capTotal);
        return nullptr;
    }
    if (rc != CU_PSTATE_OK || !ctx.blob) return nullptr;

    if (ctx.blob->readMs > 30.0)
        g_H->log(g_H, CU_LOG_WARN, "preset undo: getState of dev %llx took %.1f ms (%zu B)",
                 static_cast<unsigned long long>(id), ctx.blob->readMs, total);
    return ctx.blob;
}

void onRestoredParamSink(void* user, uint32_t tag, float normalized)
{
    auto* map = static_cast<std::unordered_map<uint32_t, float>*>(user);
    (*map)[tag] = normalized;
}

bool applyState(CuDeviceId id, const StateBlob& b, double* msOut, std::unordered_map<uint32_t, float>* restoredOut)
{
    CuPluginStateView view{};
    view.structSize = sizeof(CuPluginStateView);
    view.hasPresetName = b.hasName ? 1u : 0u;
    view.compData = b.comp.empty() ? nullptr : b.comp.data();
    view.compSize = b.comp.size();
    view.ctrlData = b.ctrl.empty() ? nullptr : b.ctrl.data();
    view.ctrlSize = b.ctrl.size();
    view.presetNameUtf8 = b.hasName ? b.presetNameUtf8.c_str() : nullptr;
    view.instanceToken = b.instanceToken;
    size_t cn = std::min(b.cls.size(), sizeof(view.classId) - 1);
    std::memcpy(view.classId, b.cls.data(), cn);
    view.classId[cn] = '\0';

    int rc = g_pl->writeState(id, &view, restoredOut ? &onRestoredParamSink : nullptr, restoredOut, msOut);
    return rc == CU_PSTATE_OK;
}

void touchDev(uint64_t id)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(id);
    if (it == g_devs.end()) return;
    vl::touchDevice(it->second, GetTickCount64());
    it->second.preBurst.reset();
}

bool noteInstrumentEdit(uint64_t id, const CuMixerGateArgs* args, CuMixerGateCtx* ctx)
{
    if (!onUiThread()) return true;
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    DevInfo& d = g_devs[id];
    vl::EditNote n = vl::noteEdit(
        d, now, args->hasValue != 0,
        [args] { return args->tag; },
        [ctx] {
            float v = 0.0f;
            g_mh->readGateValueNormalized(ctx, &v);
            return v;
        },
        d.snap != nullptr, d.preBurst != nullptr);
    if (!n.record) {
        if (n.logEcho)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx re-sent restored values after the restore; not recorded in History",
                     static_cast<unsigned long long>(id));
        return false;
    }
    if (n.dropSwitchBefore) d.swBefore.reset();
    if (n.takePreBurst) d.preBurst = d.snap;
    return true;
}

void onSwitchTrigger(uint64_t id, const std::string& cls, const BlobPtr& exact, bool loading, bool insert)
{
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    DevInfo& d = g_devs[id];
    if (insert) d.insert = true;
    if (d.cls.empty()) d.cls = cls;
    vl::TriggerResult r = vl::applySwitchTrigger(d, now, exact != nullptr, loading, d.snap != nullptr, d.preBurst != nullptr);
    if (r.expired) d.swBefore.reset();
    if (r.outcome != vl::TriggerOutcome::Armed) return;
    d.swBefore = beforeOf(r.before, d, exact);
    g_anyPending = true;
}

void clearCarrierCandidates()
{
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& kv : g_devs) {
        DevInfo& d = kv.second;
        d.carMs = 0;
        d.carBefore.reset();
        d.carRead.reset();
    }
}

void dropCarrierCandidates()
{
    std::vector<uint64_t> dropped;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!d.carMs) continue;
            d.carMs = 0;
            d.carBefore.reset();
            d.carRead.reset();
            d.dirty = true;
            d.preBurst.reset();
            dropped.push_back(kv.first);
        }
    }
    for (uint64_t id : dropped)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: an Undo / Redo ran while dev %llx waited to see whether its state change was a load: that load gets no History entry",
                 static_cast<unsigned long long>(id));
}

void sweepGoneDevices(const char* why)
{
    if (!onUiThread()) return;
    std::vector<uint64_t> ids;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_groups.empty() && g_devs.empty()) return;
        for (const auto& g : g_groups) ids.push_back(g->devId);
        for (const auto& kv : g_devs) ids.push_back(kv.first);
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::vector<uint64_t> gone;
    for (uint64_t id : ids)
        if (id && !g_pl->exists(id)) gone.push_back(id);
    if (gone.empty()) return;
    auto isGone = [&](uint64_t id) { return std::binary_search(gone.begin(), gone.end(), id); };
    size_t groups = 0, snaps = 0, before, after, left;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        before = g_liveBytes.load();
        for (auto it = g_changes.begin(); it != g_changes.end();)
            it = isGone(it->second->devId) ? g_changes.erase(it) : std::next(it);
        for (auto it = g_groups.begin(); it != g_groups.end();) {
            if (isGone((*it)->devId)) {
                (*it)->before.reset();
                (*it)->after.reset();
                (*it)->leader = 0;
                it = g_groups.erase(it);
                ++groups;
            } else ++it;
        }
        for (auto it = g_devs.begin(); it != g_devs.end();) {
            if (isGone(it->first)) {
                if (it->second.snap) ++snaps;
                it = g_devs.erase(it);
            } else ++it;
        }
        for (uint64_t id : gone) g_overCapIns.erase(id);
        after = g_liveBytes.load();
        left = g_groups.size();
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: %s: %zu device(s) gone, %zu History entr%s and %zu snapshot(s) released; plug-in states held %zu B -> %zu B (%zu entries left)",
             why, gone.size(), groups, groups == 1 ? "y" : "ies", snaps, before, after, left);
}

void scanDevices(bool withInserts)
{
    // Omit CU_PLIST_UNBOUND_RACK: unbound rack instruments are excluded from active snapshots (B9).
    uint32_t flags = CU_PLIST_TRACK_INSTRUMENTS | CU_PLIST_RACK_INSTRUMENTS |
                     (withInserts ? CU_PLIST_OPEN_INSERTS : 0u);
    size_t count = g_pl->list(flags, nullptr, 0);
    std::vector<CuPluginListEntry> entries(count);
    if (count > 0) {
        size_t got = g_pl->list(flags, entries.data(), entries.size());
        if (got < entries.size()) entries.resize(got);
    }

    std::vector<uint64_t> found, foundInserts;
    for (const auto& e : entries) {
        if (e.kind == CU_PDEV_INSERT) foundInserts.push_back(e.id);
        else if (e.kind == CU_PDEV_TRACK_INSTRUMENT || (e.kind == CU_PDEV_RACK_INSTRUMENT && e.rackOutputActive))
            found.push_back(e.id);
    }

    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    for (uint64_t id : found) g_devs.try_emplace(id);
    for (uint64_t id : foundInserts) {
        auto r = g_devs.try_emplace(id);
        r.first->second.insert = true;
        if (!r.first->second.editorSeen) {
            r.first->second.editorSeen = true;
            g_H->log(g_H, CU_LOG_INFO, "preset undo: insert dev %llx, plug-in editor open: its state is kept for whole-preset Undo",
                     static_cast<unsigned long long>(id));
        }
    }
    for (auto it = g_devs.begin(); it != g_devs.end();) {
        DevInfo& d = it->second;
        bool isFound = std::find(found.begin(), found.end(), it->first) != found.end() ||
                       std::find(foundInserts.begin(), foundInserts.end(), it->first) != foundInserts.end();
        bool busy = vl::deviceEntryBusy(d, d.curGroup != nullptr, now);
        if (!isFound && !busy) {
            if (d.snap && (!d.insert || d.editorSeen))
                g_H->log(g_H, CU_LOG_INFO, d.insert ? "preset undo: insert dev %llx: editor closed or insert gone, its %zu B snapshot is freed"
                                                    : "preset undo: dev %llx left the active project, its %zu B snapshot is freed",
                         static_cast<unsigned long long>(it->first), d.snap->bytes());
            it = g_devs.erase(it);
        } else {
            ++it;
        }
    }
}

BlobPtr captureForGroup(const Group& g)
{
    CuPluginDeviceInfo info{};
    if (!describeDevice(g.devId, info) || !isActiveDeviceKind(info)) return nullptr;
    bool big = false;
    return captureState(g.devId, &big);
}

bool runWholeState(Group& g, int dir)
{
    CuPluginDeviceInfo info{};
    if (!describeDevice(g.devId, info) || !isActiveDeviceKind(info)) return false;
    bool isInsert = (info.kind == CU_PDEV_INSERT);
    if (!wholeStateAllowedCls(info.classId, isInsert)) return false;

    BlobPtr target;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        target = (dir == 1) ? g.before : g.after;
    }
    if (!target) return false;

    double ms = 0.0;
    std::unordered_map<uint32_t, float> restored;
    bool applied;
    {
        struct ApplyScope { ApplyScope() { g_applying = true; } ~ApplyScope() { g_applying = false; } } scope;
        applied = applyState(g.devId, *target, &ms, &restored);
    }
    if (!applied) {
        g_H->log(g_H, CU_LOG_WARN, "preset undo: applying the stored state of dev %llx failed, using Cubase's value replay",
                 static_cast<unsigned long long>(g.devId));
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g.undone = (dir == 1);
        auto it = isInsert ? g_devs.try_emplace(g.devId).first : g_devs.find(g.devId);
        if (isInsert) it->second.insert = true;
        if (it != g_devs.end()) {
            DevInfo& d = it->second;
            d.snap = target;
            d.preBurst.reset();
            d.swBefore.reset();
            d.carBefore.reset();
            d.carRead.reset();
            uint64_t bytes = target->comp.size() + target->ctrl.size();
            vl::markRestored(d, GetTickCount64(), bytes, std::move(restored));
        }
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: %s applied whole state of dev %llx (%zu + %zu B) in %.1f ms",
             dir == 1 ? "Undo" : "Redo", static_cast<unsigned long long>(g.devId), target->comp.size(), target->ctrl.size(), ms);
    return true;
}

CuMixerChangeId buildCarrierEntry(CuDeviceId id, std::string* titleOut)
{
    CuPluginParamInfo pi{};
    pi.structSize = sizeof(CuPluginParamInfo);
    if (!g_pl->pickAutomatableParam(id, /*fromEnd=*/1, &pi)) {
        g_H->log(g_H, CU_LOG_WARN, "preset undo: no automatable parameter to hang a History entry on for dev %llx",
                 static_cast<unsigned long long>(id));
        return 0;
    }
    g_lastCarrierTag = pi.tag;

    char titleBuf[512]{};
    int diag = CU_CAR_OK;
    CuMixerChangeId changeId = g_mh->pushValueCarrier(id, pi.tag, pi.normalized, pi.titleUtf8,
                                                      carrierSuffixUtf8(), titleBuf, sizeof titleBuf, &diag);
    if (!changeId) {
        if (diag == CU_CAR_FAULT_CONSTRUCT || diag == CU_CAR_NO_CHANNEL) {
            g_carrierOk = false;
            clearCarrierCandidates();
            g_H->log(g_H, CU_LOG_ERROR,
                     diag == CU_CAR_FAULT_CONSTRUCT
                         ? "preset undo: building a History entry faulted; History entries for plug-in loads are off for this session"
                         : "preset undo: a History entry could not be bound to a channel; History entries for plug-in loads are off for this session");
        } else if (diag == CU_CAR_FAULT_COMMIT) {
            g_carrierOk = false;
            clearCarrierCandidates();
            g_H->log(g_H, CU_LOG_ERROR, "preset undo: committing a History entry faulted; History entries for plug-in loads are off for this session");
        } else if (diag == CU_CAR_NO_SERVICE || diag == CU_CAR_ALLOC_FAILED) {
            g_H->log(g_H, CU_LOG_WARN, "preset undo: History entry for dev %llx not built (stage 1, code %d)",
                     static_cast<unsigned long long>(id), diag);
        } else {
            // CU_CAR_EMPTY_ACTION and CU_CAR_NO_CHANNEL_AT_COMMIT: nothing was added, the carrier stays on (as before the split).
            g_H->log(g_H, CU_LOG_WARN, "preset undo: History entry for dev %llx not committed (code %d)",
                     static_cast<unsigned long long>(id), diag);
        }
        return 0;
    }
    if (titleOut) *titleOut = titleBuf;
    return changeId;
}

void onCarrierTrigger(CuDeviceId id, const CuPluginDeviceInfo& info, int32_t flags)
{
    if (!g_carrierOk || g_applying || !g_carrierEnabled.load() || !classGetsCarrier(lowerTrim(info.classId))) return;
    uint64_t now = GetTickCount64();
    if (!info.editorOpen) {
        static auto& s_logged = *new std::unordered_set<uint64_t>;
        if (s_logged.size() < 256 && s_logged.insert(id).second)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change while its plug-in window is closed: not treated as a load",
                     static_cast<unsigned long long>(id));
        return;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(id);
    if (it == g_devs.end()) return;
    DevInfo& d = it->second;
    vl::CarrierSignal sig = vl::carrierSignal(d, now, d.preBurst != nullptr, d.snap != nullptr);
    if (sig.ignored) return;
    d.carRead.reset();
    if (sig.started) {
        d.carBefore = beforeOf(sig.before, d);
        g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a possible load (restartComponent 0x%x), before-state %s; its state is read after %llu ms of quiet",
                 static_cast<unsigned long long>(id), static_cast<unsigned>(flags), d.carBefore ? "kept" : "NOT available",
                 static_cast<unsigned long long>(kSettleMs));
    }
}

void carrierFinish(uint64_t id)
{
    BlobPtr before, firstLook;
    uint64_t firstMs = 0;
    bool logNoBefore = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it == g_devs.end()) return;
        DevInfo& d = it->second;
        before = d.carBefore;
        firstLook = d.carRead;
        firstMs = d.carFirstMs;
        d.carBefore.reset();
        d.carRead.reset();
        d.carMs = 0;
        if (!before && !d.carNoBeforeLogged) { d.carNoBeforeLogged = true; logNoBefore = true; }
    }
    CuPluginDeviceInfo info{};
    if (!describeDevice(id, info)) return;
    // Same order as before the split: an unbound rack instrument is not an active kind, so it returns here without a log line.
    if (!isActiveDeviceKind(info) || !g_carrierEnabled.load() || !wholeStateAllowedCls(info.classId, info.kind == CU_PDEV_INSERT))
        return;
    if (!before) {
        if (logNoBefore)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change but has no fresh before-state (state over the cap, or not read yet): that load is not undoable",
                     static_cast<unsigned long long>(id));
        return;
    }
    bool big = false;
    BlobPtr after = captureState(id, &big);
    if (!after) return;
    long long sb = static_cast<long long>(before->comp.size() + before->ctrl.size());
    long long sa = static_cast<long long>(after->comp.size() + after->ctrl.size());
    long long delta = sa - sb;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it != g_devs.end()) {
            it->second.snap = after;
            it->second.dirty = false;
            it->second.failed = false;
            it->second.preBurst.reset();
        }
    }
    if (vl::carrierDeltaTooSmall(delta)) {
        g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change, its state moved by %lld B only (under %zu): no History entry",
                 static_cast<unsigned long long>(id), delta, kCarrierMinDeltaBytes);
        return;
    }
    uint64_t now = GetTickCount64();
    long long sf = firstLook ? static_cast<long long>(firstLook->comp.size() + firstLook->ctrl.size()) : 0;
    vl::SecondLook look = vl::judgeSecondLook(firstLook != nullptr, sf, sa, now, firstMs);
    if (look != vl::SecondLook::Agree) {
        if (look == vl::SecondLook::GiveUp) {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx state kept changing for %llu ms: no History entry, ignored for %llu s",
                     static_cast<unsigned long long>(id), static_cast<unsigned long long>(kCarrierMaxWaitMs),
                     static_cast<unsigned long long>(kCarrierMuteMs / 1000));
            std::lock_guard<std::mutex> lk(g_mx);
            auto it = g_devs.find(id);
            if (it != g_devs.end()) it->second.carIgnoreUntilMs = now + kCarrierMuteMs;
            return;
        }
        g_H->log(g_H, firstLook ? CU_LOG_INFO : CU_LOG_DEBUG,
                 firstLook ? "preset undo: dev %llx state still moving (%lld B, then %lld B): looking again after %llu ms of quiet"
                           : "preset undo: dev %llx first look at the state: %lld B (before the announcement %lld B): a second look follows after %llu ms of quiet",
                 static_cast<unsigned long long>(id), firstLook ? sf : sa, firstLook ? sa : sb,
                 static_cast<unsigned long long>(kSettleMs));
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it != g_devs.end() && !it->second.carMs) {
            it->second.carBefore = before;
            it->second.carRead = after;
            it->second.carFirstMs = vl::carrierFirstMsOnRearm(firstMs, now);
            it->second.carMs = now;
        }
        return;
    }
    std::string title;
    CuMixerChangeId changeId = buildCarrierEntry(id, &title);
    if (!changeId) return;
    g_mh->resetMergeWindow();

    CuMixerChangeInfo cinfo{};
    cinfo.structSize = sizeof(CuMixerChangeInfo);
    int redoIdx = g_mh->changeInfo(changeId, &cinfo) ? cinfo.redoStateIdx : -1;

    auto g = std::make_shared<Group>();
    g->devId = id;
    g->before = before;
    g->after = after;
    g->announced = true;
    g->retitle = true;
    g->leader = changeId;
    g->members = 1;
    g->leaderRedoIdx = redoIdx;
    size_t held;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_groups.push_back(g);
        g_changes[changeId] = g;
        auto it = g_devs.find(id);
        if (it != g_devs.end()) it->second.latest = g;
        held = g_liveBytes.load();
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: History entry \"%s\" for dev %llx carries its whole state (before %lld B, after %lld B, read in %.1f ms); anchored on parameter tag 0x%x; states held now %zu B",
             title.c_str(), static_cast<unsigned long long>(id), sb, sa, after->readMs, g_lastCarrierTag, held);
}

void resolveCarriers(uint64_t now)
{
    uint64_t ready = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            vl::CarrierStep step = vl::stepCarrierCandidate(d, now);
            if (step == vl::CarrierStep::Idle) continue;
            if (step == vl::CarrierStep::GaveUp) {
                d.carBefore.reset();
                d.carRead.reset();
                g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx kept announcing for %llu ms: not treated as a load, ignored for %llu s",
                         static_cast<unsigned long long>(kv.first), static_cast<unsigned long long>(kCarrierMaxWaitMs),
                         static_cast<unsigned long long>(kCarrierMuteMs / 1000));
                continue;
            }
            if (step == vl::CarrierStep::Stale) {
                d.carBefore.reset();
                d.carRead.reset();
                continue;
            }
            if (step == vl::CarrierStep::Ready && !ready) ready = kv.first;
        }
    }
    if (ready) carrierFinish(ready);
}

// ======================= Service Callbacks =======================

int onMixerGate(void*, const CuMixerGateArgs* args, CuMixerGateCtx* ctx)
{
    if (!g_active.load(std::memory_order_acquire) || !args) return CU_MH_PASS;

    if (args->hasValue && args->inSynthSetFx)
        return CU_MH_DENY;

    if (args->origResult) {
        if (args->hasValue && onUiThread() && g_enabled.load(std::memory_order_relaxed) &&
            g_insertsEnabled.load(std::memory_order_relaxed) && args->isPlugInParam &&
            args->deviceKind == CU_PDEV_INSERT && args->deviceId != 0) {
            bool known = false;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                auto it = g_devs.find(args->deviceId);
                known = it != g_devs.end() && it->second.insert;
            }
            if (known)
                return noteInstrumentEdit(args->deviceId, args, ctx) ? CU_MH_PASS : CU_MH_DENY;
        }
        return CU_MH_PASS;
    }

    if (!args->hasValue || !args->isAutomatable || !args->isPlugInParam || args->deviceId == 0)
        return CU_MH_PASS;

    if (args->deviceKind == CU_PDEV_TRACK_INSTRUMENT ||
        (args->deviceKind == CU_PDEV_RACK_INSTRUMENT && args->rackOutputActive)) {
        return noteInstrumentEdit(args->deviceId, args, ctx) ? CU_MH_ALLOW : CU_MH_DENY;
    }

    return CU_MH_PASS;
}

void onMixerChangeBound(void*, CuMixerChangeId changeId, const CuMixerChangeInfo* info, int inCommit)
{
    if (!g_active.load(std::memory_order_acquire) || !changeId || !info || !onUiThread() || !inCommit) return;

    if (!vl::isFreshValueChange([info] { return info->type; },
                                [info] { return info->undoStateIdx; },
                                [info] { return info->redoStateIdx; },
                                [info] { return info->hasChannel != 0; }))
        return;

    uint64_t devId = info->deviceId;
    uint64_t now = GetTickCount64();
    bool needGroup = false, isInsert = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(devId);
        if (it == g_devs.end()) return;
        needGroup = !it->second.curGroup;
        isInsert = it->second.insert;
    }
    // Host-level tags on inserts (below paramTagBase, e.g. bypass 0x1002 / side-chain 0x100B) are not plug-in state.
    if (isInsert && !info->isPlugInParam) return;
    if (needGroup) {
        if (!g_pl->exists(devId) || !wholeStateAllowedId(devId, isInsert)) return;
    }

    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(devId);
    if (it == g_devs.end()) return;
    DevInfo& d = it->second;
    if (g_changes.count(changeId)) return;

    bool carBurst = d.carMs != 0 && g_carrierOk;
    BlobPtr carBefore = d.carBefore;
    if (!d.curGroup) {
        bool announced = vl::announcedSwitch(d.swPending, d.swStarted, now, d.swMs);
        vl::BeforeSource src = vl::pickGroupBefore(announced, d.swBefore != nullptr, d.preBurst != nullptr,
                                                   carBurst, carBefore != nullptr, d.dirty, d.snap != nullptr);
        BlobPtr before = beforeOf(src, d);
        if (!before) return;
        auto g = std::make_shared<Group>();
        g->devId = devId;
        g->before = before;
        g->announced = announced;
        g->carBurst = carBurst;
        g->leader = changeId;
        d.curGroup = g;
        d.latest = g;
        g_groups.push_back(g);
        g_groupDevs.push_back(devId);
    }
    d.curGroup->members++;
    g_changes[changeId] = d.curGroup;
}

void onMixerCommitIdlePre(void*, const CuMixerTrackerState* st, CuMixerCommitCtx* ctx)
{
    if (g_uiThread.load(std::memory_order_acquire) == 0)
        g_uiThread.store(GetCurrentThreadId(), std::memory_order_release);

    if (!g_active.load(std::memory_order_acquire) || !st || !ctx || st->projectToken == 0) return;
    if (st->hasPendingStructural) return;

    void* projTok = reinterpret_cast<void*>(st->projectToken);
    if (st->pendingCount == 0 && st->stagedCount == 0) {
        if (!g_deadStamps.empty())
            vl::clearDeadStampsForProject(g_deadStamps, projTok);
        return;
    }

    if (!st->hasHostClock || !vl::quietPeriodElapsed(st->hostClockSec, st->lastChangeSec, st->quietPeriodSec))
        return;

    std::vector<CuMixerValueKey> pendingRaw, stagedRaw;
    if (st->pendingCount > 0) {
        size_t n = g_mh->listPendingKeys(ctx, nullptr, 0);
        pendingRaw.resize(n);
        if (n > 0) {
            size_t got = g_mh->listPendingKeys(ctx, pendingRaw.data(), pendingRaw.size());
            if (got < pendingRaw.size()) pendingRaw.resize(got);
        }
    }
    if (st->stagedCount > 0) {
        size_t n = g_mh->listStagedKeys(ctx, nullptr, 0);
        stagedRaw.resize(n);
        if (n > 0) {
            size_t got = g_mh->listStagedKeys(ctx, stagedRaw.data(), stagedRaw.size());
            if (got < stagedRaw.size()) stagedRaw.resize(got);
        }
    }

    std::vector<ValueKey> deadPending, unboundPending, deadStaged, unboundStaged, liveStaged;
    bool hasLivePendingReady = false;
    size_t editingCount = 0;

    for (const auto& rk : pendingRaw) {
        ValueKey k{ rk.deviceId, rk.tag, 0 };
        CuMixerKeyStatus ks{};
        ks.structSize = sizeof(CuMixerKeyStatus);
        g_mh->probeKey(&rk, &ks);
        if (!ks.alive) {
            deadPending.push_back(k);
        } else if (ks.isEditing) {
            ++editingCount;
        } else if (isUnboundRackDevice(k.instanceId)) {
            unboundPending.push_back(k);
        } else {
            hasLivePendingReady = true;
        }
    }

    for (const auto& rk : stagedRaw) {
        ValueKey k{ rk.deviceId, rk.tag, 0 };
        CuMixerKeyStatus ks{};
        ks.structSize = sizeof(CuMixerKeyStatus);
        g_mh->probeKey(&rk, &ks);
        if (!ks.alive) {
            deadStaged.push_back(k);
        } else if (isUnboundRackDevice(k.instanceId)) {
            unboundStaged.push_back(k);
        } else {
            liveStaged.push_back(k);
        }
    }

    if (!g_deadStamps.empty())
        vl::dropReturnedDeadStamps(g_deadStamps, projTok, deadPending, deadStaged);

    for (const auto& k : unboundPending) {
        CuMixerValueKey rk{ k.instanceId, k.tag, 0 };
        g_mh->erasePendingKey(ctx, &rk);
    }
    for (const auto& k : unboundStaged) {
        CuMixerValueKey rk{ k.instanceId, k.tag, 0 };
        g_mh->eraseStagedKey(ctx, &rk);
    }

    bool demandPrune = vl::demandPrune(hasLivePendingReady, editingCount, !liveStaged.empty());
    if (!deadPending.empty() || !deadStaged.empty()) {
        uint64_t nowMs = GetTickCount64();
        std::vector<ValueKey> deadToErasePending, deadToEraseStaged;

        for (const auto& k : deadPending) {
            bool expired = vl::recordAndCheckDeadGrace(g_deadStamps, projTok, k, nowMs);
            if (vl::pruneDeadKeyNow(demandPrune, expired))
                deadToErasePending.push_back(k);
        }
        for (const auto& k : deadStaged) {
            bool expired = vl::recordAndCheckDeadGrace(g_deadStamps, projTok, k, nowMs);
            if (vl::pruneDeadKeyNow(demandPrune, expired))
                deadToEraseStaged.push_back(k);
        }

        for (const auto& k : deadToErasePending) {
            CuMixerValueKey rk{ k.instanceId, k.tag, 0 };
            g_mh->erasePendingKey(ctx, &rk);
            vl::removeDeadStamp(g_deadStamps, projTok, k);
        }
        for (const auto& k : deadToEraseStaged) {
            CuMixerValueKey rk{ k.instanceId, k.tag, 0 };
            g_mh->eraseStagedKey(ctx, &rk);
            vl::removeDeadStamp(g_deadStamps, projTok, k);
        }
    }

    if (!liveStaged.empty()) {
        CuMixerTrackerState cur{};
        cur.structSize = sizeof(CuMixerTrackerState);
        if (g_mh->trackerState(&cur) &&
            vl::shouldFlushStaged([&cur] { return cur.pendingCount; }, [&cur] { return cur.stagedCount; })) {
            CuMixerValueKey first{ liveStaged[0].instanceId, liveStaged[0].tag, 0 };
            g_mh->flushStaged(ctx, &first);
        }
    }
}

void onMixerCommitIdlePost(void*, const CuMixerTrackerState* st)
{
    if (!g_active.load(std::memory_order_acquire) || !onUiThread()) return;
    uint64_t now = GetTickCount64();
    refreshSettings(now, 5000);
    bool enabled = g_enabled.load();

    auto isTrackerIdle = [](const CuMixerTrackerState* s) {
        return s && s->projectToken != 0 &&
               vl::historyIdle([s] { return s->hasPendingStructural != 0; },
                               [s] { return s->pendingCount; },
                               [s] { return s->stagedCount; });
    };
    bool idle = isTrackerIdle(st);

    // 1. Groups opened by this commit
    std::vector<uint64_t> opened;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        opened.swap(g_groupDevs);
    }
    for (uint64_t id : opened) {
        GroupPtr g;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            auto it = g_devs.find(id);
            if (it != g_devs.end()) {
                g = it->second.curGroup;
                it->second.curGroup.reset();
                it->second.swPending = false;
                it->second.swBefore.reset();
            }
        }
        if (!g) continue;
        bool keep;
        int members;
        BlobPtr afterEarly;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            members = g->members;
            keep = vl::groupKept(g->announced, members, [] { return g_minBurst.load(); });
        }
        if (!keep && g->carBurst && g_carrierOk) {
            afterEarly = captureForGroup(*g);
            if (afterEarly && g->before) {
                long long dl = static_cast<long long>(afterEarly->comp.size() + afterEarly->ctrl.size()) -
                               static_cast<long long>(g->before->comp.size() + g->before->ctrl.size());
                keep = !vl::carrierDeltaTooSmall(dl);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (!keep) {
                size_t gone = g->leader ? g_changes.erase(g->leader) : 0;
                if (vl::leaderEraseNotEnough(gone, members))
                    for (auto it = g_changes.begin(); it != g_changes.end();)
                        it = (it->second == g) ? g_changes.erase(it) : std::next(it);
                g_groups.erase(std::remove(g_groups.begin(), g_groups.end(), g), g_groups.end());
                g->before.reset();
                auto di = g_devs.find(id);
                if (di != g_devs.end()) { di->second.dirty = true; di->second.preBurst.reset(); }
            }
        }
        if (!keep) continue;
        if (g->carBurst && g_carrierOk) {
            if (g->leader) g_mh->retitleChange(g->leader, carrierSuffixUtf8());
            std::lock_guard<std::mutex> lk(g_mx);
            g->retitle = true;
            auto di = g_devs.find(id);
            if (di != g_devs.end()) {
                di->second.carMs = 0;
                di->second.carBefore.reset();
                di->second.carRead.reset();
            }
        }
        BlobPtr after = afterEarly ? afterEarly : captureForGroup(*g);
        CuMixerChangeId leaderId = 0;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            leaderId = g->leader;
        }
        int leaderRedo = -1;
        if (leaderId) {
            CuMixerChangeInfo ci{};
            ci.structSize = sizeof(CuMixerChangeInfo);
            if (g_mh->changeInfo(leaderId, &ci)) leaderRedo = ci.redoStateIdx;
        }
        std::lock_guard<std::mutex> lk(g_mx);
        auto dev0 = g_devs.find(id);
        if (dev0 != g_devs.end()) dev0->second.preBurst.reset();
        if (after) {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: History entry of dev %llx carries its whole state (before %zu B, after %zu B read in %.1f ms, %d changes, %s)",
                     static_cast<unsigned long long>(id), g->before ? g->before->bytes() : size_t(0), after->bytes(), after->readMs, members,
                     g->announced ? "announced by the plug-in or a Cubase preset load"
                                  : (g->carBurst && members < g_minBurst.load() ? "committed while a load was waited for"
                                                                                : "burst of edits, not announced"));
            g->after = after;
            if (g->leader) g->leaderRedoIdx = leaderRedo;
            auto it = g_devs.find(id);
            if (it != g_devs.end()) { it->second.snap = after; it->second.dirty = false; it->second.failed = false; }
        } else {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: no after state for dev %llx, that entry keeps Cubase's parameter Undo",
                     static_cast<unsigned long long>(id));
            g->before.reset();
        }
    }

    // 2. Pending switches
    if (g_anyPending) {
        bool any = false;
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            vl::PendingStep step = vl::stepPendingSwitch(d, now, idle);
            if (step == vl::PendingStep::NotPending) continue;
            if (step != vl::PendingStep::Pending) { d.swBefore.reset(); continue; }
            any = true;
        }
        g_anyPending = any;
    }

    // 3. Merge check for every group
    if (idle) {
        std::vector<GroupPtr> merged;
        {
            std::vector<std::pair<GroupPtr, CuMixerChangeId>> candidates;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                for (auto& g : g_groups) {
                    if (!vl::mergeCheckApplies(g->after != nullptr, g->leader != 0, g->undone)) continue;
                    candidates.emplace_back(g, g->leader);
                }
            }
            for (const auto& [g, lid] : candidates) {
                CuMixerChangeInfo ci{};
                ci.structSize = sizeof(CuMixerChangeInfo);
                if (g_mh->changeInfo(lid, &ci) && vl::mergedByCubase(ci.redoStateIdx, g->leaderRedoIdx))
                    merged.push_back(g);
            }
        }
        for (auto& g : merged) {
            BlobPtr after = captureForGroup(*g);
            CuMixerChangeId lid = 0;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                if (!g->leader || g->undone) continue;
                lid = g->leader;
            }
            CuMixerChangeInfo ci{};
            ci.structSize = sizeof(CuMixerChangeInfo);
            int curRedo = g_mh->changeInfo(lid, &ci) ? ci.redoStateIdx : -1;

            std::lock_guard<std::mutex> lk(g_mx);
            if (!g->leader || g->undone) continue;
            g->leaderRedoIdx = curRedo;
            if (after) {
                g->after = after;
                auto it = g_devs.find(g->devId);
                if (it != g_devs.end()) { it->second.snap = after; it->second.dirty = false; it->second.failed = false; }
                g_H->log(g_H, CU_LOG_INFO, "preset undo: a later burst was merged into the entry of dev %llx, after state read again",
                         static_cast<unsigned long long>(g->devId));
            } else {
                g->after.reset();
                g->before.reset();
            }
        }
    }

    // 4. Re-read trackerState live after steps 1 & 3 (getState may emit edits synchronously)
    CuMixerTrackerState curSt{};
    curSt.structSize = sizeof(CuMixerTrackerState);
    idle = g_mh->trackerState(&curSt) && isTrackerIdle(&curSt);
    if (idle) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) kv.second.preBurst.reset();
    }

    if (!vl::pumpDue(now, g_lastPumpMs)) return;
    g_lastPumpMs = now;
    if (vl::sweepDue(now, g_lastSweepMs)) { g_lastSweepMs = now; sweepGoneDevices("periodic"); }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs)
            if (vl::shouldClearRestored(kv.second, now)) kv.second.restored.clear();
    }
    if (!idle) return;

    if (!enabled) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            kv.second.snap.reset();
            kv.second.preBurst.reset();
            kv.second.dirty = true;
            kv.second.carMs = 0;
            kv.second.carBefore.reset();
            kv.second.carRead.reset();
        }
        return;
    }

    if (g_carrierOk) resolveCarriers(now);

    bool withInserts = g_insertsEnabled.load();
    if (vl::scanDue(now, g_lastScanMs, withInserts)) {
        g_lastScanMs = now;
        scanDevices(withInserts);
    }

    uint64_t pick = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!vl::snapshotRefreshDue(d, d.snap != nullptr, now)) continue;
            pick = kv.first;
            break;
        }
    }
    if (!pick) return;

    CuPluginDeviceInfo pickInfo{};
    if (!describeDevice(pick, pickInfo) || !isActiveDeviceKind(pickInfo)) {
        std::lock_guard<std::mutex> lk(g_mx);
        g_devs.erase(pick);
        return;
    }
    bool pickIsInsert = (pickInfo.kind == CU_PDEV_INSERT);
    if (pickIsInsert && (!g_insertsEnabled.load() || !pickInfo.editorOpen)) {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(pick);
        if (it != g_devs.end()) {
            it->second.snap.reset();
            it->second.preBurst.reset();
            it->second.dirty = true;
            it->second.retryAtMs = now + kScanInsertsEveryMs;
        }
        return;
    }
    std::string cls = pickInfo.classId;
    bool optedOut = classOptedOut(lowerTrim(cls));
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(pick);
        if (it == g_devs.end()) return;
        it->second.cls = cls;
        if (!it->second.seen) { it->second.seen = true; first = true; }
        if (first && pickIsInsert) {
            if (g_seenInserts.size() > 4096) g_seenInserts.clear();
            first = g_seenInserts.insert(pick).second;
        }
        if (optedOut) { it->second.snap.reset(); it->second.failed = true; it->second.dirty = false; }
    }
    if (first)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: %s dev %llx, plug-in class id %s%s",
                 pickIsInsert ? "insert" : "instrument",
                 static_cast<unsigned long long>(pick), cls.c_str(), optedOut ? " (opted out in the settings)" : "");
    if (optedOut) return;

    bool big = false;
    BlobPtr b = captureState(pick, &big);
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(pick);
    if (it == g_devs.end()) return;
    DevInfo& d = it->second;
    d.preBurst.reset();
    if (b) {
        d.snap = b;
        d.dirty = false;
        d.failed = false;
    } else {
        d.failed = true;
        d.retryAtMs = vl::captureRetryAtMs(now, big);
        if (big) d.snap.reset();
    }
}

void onMixerUndoRedo(void*, CuMixerChangeId changeId, const CuMixerChangeInfo* info, int dir)
{
    if (!g_active.load(std::memory_order_acquire) || !changeId || !info) return;
    if (g_carrierOk && onUiThread()) dropCarrierCandidates();

    GroupPtr g;
    bool startPass = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_changes.empty()) {
            auto it = g_changes.find(changeId);
            if (it != g_changes.end()) {
                g = it->second;
                if (vl::startsNewPass(g->lastDir, dir, g->calls, g->members)) {
                    g->calls = 0;
                    g->lastDir = dir;
                    startPass = true;
                }
                ++g->calls;
            }
        }
    }
    if (!g) {
        if (info->type == 1) touchDev(info->deviceId);
        return;
    }
    if (startPass) {
        bool done = onUiThread() && info->hasChannel != 0 && runWholeState(*g, dir);
        if (!done) touchDev(g->devId);
    }
}

void onMixerChangeFreed(void*, CuMixerChangeId changeId)
{
    if (!g_active.load(std::memory_order_acquire) || !changeId) return;
    uint64_t devId = 0;
    size_t held = 0;
    bool freed = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_changes.empty()) return;
        auto it = g_changes.find(changeId);
        if (it == g_changes.end()) return;
        GroupPtr g = it->second;
        g_changes.erase(it);
        if (g->leader == changeId) g->leader = 0;
        if (--g->members <= 0) {
            devId = g->devId;
            g_groups.erase(std::remove(g_groups.begin(), g_groups.end(), g), g_groups.end());
            g->before.reset();
            g->after.reset();
            g.reset();
            held = g_liveBytes.load();
            freed = true;
        }
    }
    if (freed)
        g_H->log(g_H, CU_LOG_DEBUG, "preset undo: Cubase freed the last History entry of a group of dev %llx (Redo dropped, History trimmed or project closed): its states are released; states held now %zu B",
                 static_cast<unsigned long long>(devId), held);
}

void onMixerFormatName(void*, CuMixerChangeId changeId, int inCommit)
{
    if (!g_active.load(std::memory_order_acquire) || !g_carrierOk || !changeId || !onUiThread() || !inCommit) return;
    bool retitle = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_changes.find(changeId);
        retitle = it != g_changes.end() && it->second->retitle;
    }
    if (retitle) g_mh->retitleChange(changeId, carrierSuffixUtf8());
}

void onPluginRestartComponent(void*, CuDeviceId id, int32_t flags, int inSynthSetFx)
{
    if (!g_active.load(std::memory_order_acquire) || !id || !vl::restartAnnouncesSwitch(flags) ||
        !onUiThread() || inSynthSetFx)
        return;

    CuPluginDeviceInfo info{};
    if (!describeDevice(id, info) || !isActiveDeviceKind(info)) return;

    refreshSettings(GetTickCount64(), 1000);
    bool isInsert = (info.kind == CU_PDEV_INSERT);
    bool known = true;
    if (isInsert) {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        known = it != g_devs.end() && it->second.insert;
    }
    if (known && wholeStateAllowedCls(info.classId, isInsert)) {
        if (g_carrierOk) onCarrierTrigger(id, info, flags);
        onSwitchTrigger(id, info.classId, BlobPtr(), false, isInsert);
    }
}

void onPluginLoadPresetBegin(void*, CuDeviceId id, int inSynthSetFx)
{
    uint64_t armedId = 0;
    if (g_active.load(std::memory_order_acquire) && id && onUiThread() && !inSynthSetFx) {
        CuPluginDeviceInfo info{};
        if (describeDevice(id, info) && isActiveDeviceKind(info)) {
            refreshSettings(GetTickCount64(), 1000);
            bool isInsert = (info.kind == CU_PDEV_INSERT);
            if (wholeStateAllowedCls(info.classId, isInsert)) {
                bool overCap = false;
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    auto it = g_devs.find(id);
                    auto oc = g_overCapIns.find(id);
                    overCap = vl::overCapAtLoad(it != g_devs.end(), it != g_devs.end() ? it->second.lastBytes : size_t(0),
                                                oc != g_overCapIns.end(), oc != g_overCapIns.end() ? oc->second : size_t(0), g_capState);
                    if (oc != g_overCapIns.end()) g_overCapIns.erase(oc);
                }
                bool big = false;
                if (overCap)
                    g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx was over the per-state cap, loadPreset does not read it in full",
                             static_cast<unsigned long long>(id));
                BlobPtr exact = overCap ? BlobPtr() : captureState(id, &big);
                if (exact) {
                    onSwitchTrigger(id, exact->cls, exact, true, isInsert);
                    armedId = id;
                }
            }
        }
    }
    g_armedLoads.push_back(armedId);
}

void onPluginLoadPresetEnd(void*, CuDeviceId)
{
    if (g_armedLoads.empty()) return;
    uint64_t armedId = g_armedLoads.back();
    g_armedLoads.pop_back();
    if (!armedId) return;
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(armedId);
    if (it != g_devs.end()) vl::loadPresetDone(it->second, now);
}

void onHostEvent(void*, CuEvent ev)
{
    if (ev == CU_EVENT_PROJECT_CHANGED && g_active.load(std::memory_order_acquire))
        sweepGoneDevices("project changed");
}

bool pluginsApiComplete(const CuPluginsApi* p)
{
    return CU_SVC_HAS_FN(CuPluginsApi, p, exists) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, describe) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, list) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, editorOpen) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, inSynthSetFx) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, readState) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, writeState) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, pickAutomatableParam) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, subscribeEvents) &&
           CU_SVC_HAS_FN(CuPluginsApi, p, unsubscribeEvents);
}

bool mixerHistoryApiComplete(const CuMixerHistoryApi* m)
{
    return CU_SVC_HAS_FN(CuMixerHistoryApi, m, subscribe) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, unsubscribe) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, hostClockSec) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, trackerState) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, readGateValueNormalized) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, changeInfo) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, resetMergeWindow) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, listPendingKeys) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, listStagedKeys) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, probeKey) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, erasePendingKey) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, eraseStagedKey) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, flushStaged) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, pushValueCarrier) &&
           CU_SVC_HAS_FN(CuMixerHistoryApi, m, retitleChange);
}

} // namespace

extern "C" CU_EXPORT int CubaysModMain(const CuHost* host)
{
    if (!host || !host->log) return 1;
    g_H = host;

    if (!host->settingGet) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: settings API unavailable");
        return 1;
    }

    const CuPluginsApi* pl = cuGetPluginsApi(host);
    const CuMixerHistoryApi* mh = cuGetMixerHistoryApi(host);
    if (!pluginsApiComplete(pl) || !mixerHistoryApiComplete(mh)) {
        g_H->log(g_H, CU_LOG_WARN,
                 "inactive: required core services unavailable on Cubase %s (plugins=%s, mixer_history=%s)",
                 host->hostVersion ? host->hostVersion : "(unknown)",
                 pluginsApiComplete(pl) ? "ok" : "unavailable",
                 mixerHistoryApiComplete(mh) ? "ok" : "unavailable");
        return 1;
    }

    g_pl = pl;
    g_mh = mh;
    g_carrierOk = true;

    CuPluginEventCallbacks plCbs{};
    plCbs.structSize = sizeof(CuPluginEventCallbacks);
    plCbs.onRestartComponent = &onPluginRestartComponent;
    plCbs.onLoadPresetBegin  = &onPluginLoadPresetBegin;
    plCbs.onLoadPresetEnd    = &onPluginLoadPresetEnd;
    g_plToken = pl->subscribeEvents(host, &plCbs, nullptr);
    if (!g_plToken) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to subscribe to cubays.exp.plugins");
        g_pl = nullptr;
        g_mh = nullptr;
        return 1;
    }

    CuMixerHistoryCallbacks mhCbs{};
    mhCbs.structSize = sizeof(CuMixerHistoryCallbacks);
    mhCbs.flags = CU_MH_FLAG_GATE_VALUES_ONLY | CU_MH_FLAG_FIXUP_CHANNEL_BIND;
    mhCbs.onGate           = &onMixerGate;
    mhCbs.onChangeBound    = &onMixerChangeBound;
    mhCbs.onCommitIdlePre  = &onMixerCommitIdlePre;
    mhCbs.onCommitIdlePost = &onMixerCommitIdlePost;
    mhCbs.onUndoRedo       = &onMixerUndoRedo;
    mhCbs.onChangeFreed    = &onMixerChangeFreed;
    mhCbs.onFormatName     = &onMixerFormatName;
    g_mhToken = mh->subscribe(host, &mhCbs, nullptr);
    if (!g_mhToken) {
        pl->unsubscribeEvents(host, g_plToken);
        g_plToken = 0;
        g_pl = nullptr;
        g_mh = nullptr;
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to subscribe to cubays.exp.mixer_history");
        return 1;
    }

    g_active.store(true, std::memory_order_release);
    if (host->subscribe) g_hostToken = host->subscribe(host, &onHostEvent, nullptr);
    g_H->log(g_H, CU_LOG_INFO,
             "active on Cubase %s (track + F11 rack instruments in MixConsole History, whole-preset Undo on, insert effects covered, History entries for plug-in loads available, caps %zu B / %zu B)",
             host->hostVersion ? host->hostVersion : "(unknown)", g_capState, g_capTotal);
    return 0;
}

extern "C" CU_EXPORT void CubaysModExit(void)
{
    g_active.store(false, std::memory_order_release);
    if (g_H && g_hostToken && g_H->unsubscribe) {
        g_H->unsubscribe(g_hostToken);
        g_hostToken = 0;
    }
    if (g_H && g_mh && g_mhToken) {
        g_mh->unsubscribe(g_H, g_mhToken);
        g_mhToken = 0;
    }
    if (g_H && g_pl && g_plToken) {
        g_pl->unsubscribeEvents(g_H, g_plToken);
        g_plToken = 0;
    }
}
