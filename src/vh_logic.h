// vst-history decision logic, kept apart from Cubase so it can be tested offline (tests/vh_logic_selftest.cpp).
//
// Plain C++ only: no Cubays SDK, no Cubase object, no Windows header. Everything here is a pure function of its arguments
// (or mutates only the state it is handed): the caller reads the clock (GetTickCount64, Cubase's transport clock), takes
// g_mx where the state is shared, and does the logging and the Cubase calls. The values and expressions are the ones
// vsthistory.cpp had before this unit existed (b345409); nothing here is allowed to change behaviour.
//
// Reads: a value that b345409 read only after an earlier test of the same expression (a field of a live Cubase object, an atomic,
// a use count) is passed as a callable (template parameter *Fn) and called only where and when the old code read it; nothing here
// allocates on the paths that ran under g_mx without allocating before.
//
// Threads: no function locks or keeps state of its own. DevState and the group / key tables are owned by vsthistory.cpp and
// stay under the same locks as before (g_mx; the dead-key stamps are UI-thread only).
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vhlogic {

// ---------------------------------------------------------------------------------------------------------------------
// Thresholds and windows
// ---------------------------------------------------------------------------------------------------------------------

constexpr uint32_t kVstParamTagBase       = 0x1069; // VstCtrlInternalEffect: tag = paramID + 0x1069; below it: host-level tags (bypass 0x1002, side-chain 0x100B)
constexpr uint32_t kRestartValueOrTitle   = 0x04 | 0x10; // kParamValuesChanged | kParamTitlesChanged
constexpr uint64_t kSettleMs              = 350;    // quiet time before a rolling snapshot is refreshed
constexpr uint64_t kSwitchExpiryMs        = 2000;   // a switch trigger that never became an entry is forgotten
constexpr uint64_t kBurstStartMs          = 300;    // the first tracked edit of a switch must follow its trigger this fast
constexpr uint64_t kApplyIgnoreMs         = 500;    // for this long after our own restore the plug-in's re-sent restored values (and restart events) are echoes
constexpr uint64_t kEchoPerMBms           = 500;    // the echo window of a restore grows with the state size (a big instrument streams longer) ...
constexpr uint64_t kEchoMaxExtraMs        = 4000;   // ... by at most this much,
constexpr uint64_t kEchoSlideMs           = 500;    // ... and every echo that is dropped keeps it open this long (while they keep coming) ...
constexpr uint64_t kEchoMaxMs             = 10000;  // ... but never longer than this after the restore
constexpr int      kDefaultMinBurstChanges = 2;     // an entry of one commit with at least this many parameter changes of one instrument is a switch even if never announced (setting wholeStateMinParams)
constexpr int      kMinBurstChangesMin    = 1;      // wholeStateMinParams: accepted range
constexpr int      kMinBurstChangesMax    = 64;
constexpr uint64_t kCaptureFailBackoffMs  = 5000;
constexpr uint64_t kCaptureBigBackoffMs   = 60000;
constexpr uint64_t kScanEveryMs           = 3000;
constexpr uint64_t kScanInsertsEveryMs    = 1000;   // an insert is picked up this fast after its editor opened
constexpr uint64_t kSweepEveryMs          = 2000;
constexpr uint64_t kPumpEveryMs           = 100;    // postCommit does its periodic work at most this often
constexpr uint64_t kInLoadBusyMs          = 10000;  // an insert entry also lives this long while a Cubase preset load of it is settling
constexpr size_t   kDefaultCapStateBytes  = 8u << 20;   // per state (component + controller)
constexpr size_t   kDefaultCapTotalBytes  = 128u << 20; // all live states of this mod
constexpr size_t   kOverCapTableMax       = 1024;   // the table of per-insert over-cap sizes is cleared past this
constexpr size_t   kMaxDeadStamps         = 256;
constexpr uint64_t kDeadKeyGraceMs        = 2000;   // Idle grace after 0.3s quiet period before pruning lone dead key

constexpr uint64_t kCarrierMaxWaitMs      = 5000;   // a plug-in that keeps announcing for this long is not loading something
constexpr uint64_t kCarrierMuteMs         = 60000;  // ... and is not asked again for this long
constexpr uint64_t kCarrierApplyIgnoreMs  = 1500;   // after our own setState: the plug-in's late restart events are echoes
constexpr uint64_t kCarrierStaleMs        = 30000;  // a load candidate that nobody finished for this long is dropped
constexpr size_t   kCarrierMinDeltaBytes  = 512;    // a state change smaller than this is not a load (Kontakt idle noise: 0 - 1 B; a load: tens of KB)

// ---------------------------------------------------------------------------------------------------------------------
// Settings: defaults, parsing, limits
// ---------------------------------------------------------------------------------------------------------------------

struct Settings {
    bool                     enabled        = true;                     // wholePresetUndo
    bool                     insertsEnabled = true;                     // wholePresetUndoInserts
    bool                     carrierEnabled = true;                     // loadUndo
    std::vector<std::string> optOut;                                    // optOutPlugins: lower-case class id fragments
    std::vector<std::string> carrierList;                               // loadUndoPlugins: lower-case class id fragments (default: Kontakt 7 / 8)
    int                      minBurst       = kDefaultMinBurstChanges;  // wholeStateMinParams
    size_t                   capState       = kDefaultCapStateBytes;    // capStateBytes / capStateMB
    size_t                   capTotal       = kDefaultCapTotalBytes;    // capTotalBytes / capTotalMB
};

// A setting reader: false = the key is not set (out untouched), true = out holds its text.
using SettingReader = std::function<bool(const char* key, std::string& out)>;

std::string              lowerTrim(std::string s);                      // trims blanks / quotes / CR LF at the ends, lower-cases
bool                     parseEnabled(const std::string& raw);          // a set value: off for false / 0 / off / no (any case), else on
std::vector<std::string> splitClassList(const std::string& raw);        // ',' ';' ' ' newline separated, each lowerTrim'd, empties dropped
int                      parseMinBurst(const std::string& raw);         // 1..64, anything else: kDefaultMinBurstChanges
size_t                   sizeSetting(const SettingReader& read, const char* keyBytes, const char* keyMb, size_t def);
Settings                 parseSettings(const SettingReader& read);      // reads the keys in the order vsthistory.cpp always did
inline bool              settingsDue(uint64_t lastReadMs, uint64_t now, uint64_t maxAgeMs)
{
    return !(lastReadMs != 0 && now - lastReadMs < maxAgeMs);
}

// ---------------------------------------------------------------------------------------------------------------------
// Opt-out and carrier class lists
// ---------------------------------------------------------------------------------------------------------------------

// True when one of the (lower-case) fragments is a substring of the (lower-case) class id; empty fragments never match.
bool classMatchesAny(const std::vector<std::string>& fragments, const std::string& clsLower);

// "<32 hex class id>-<instance>" -> the class id (stops at '-' or after 32 characters; non-ASCII becomes '?').
std::string classIdFromNodeName(const std::wstring& name);

// Master switch + insert switch + per-plug-in opt-out. enabled() is always called; insertsEnabled() only for an insert with the master
// switch on; classLower() only when the opt-out list is not empty.
template <class EnabledFn, class InsertsEnabledFn, class ClassLowerFn>
bool wholeStateAllowed(EnabledFn&& enabled, InsertsEnabledFn&& insertsEnabled, bool insert, const std::vector<std::string>& optOut, ClassLowerFn&& classLower)
{
    if (!enabled()) return false;
    if (insert && !insertsEnabled()) return false;
    if (optOut.empty()) return true;
    return !classMatchesAny(optOut, classLower());
}

// ---------------------------------------------------------------------------------------------------------------------
// Memory caps
// ---------------------------------------------------------------------------------------------------------------------

inline bool   stateOverPerStateCap(size_t total, size_t capState) { return total > capState; }
inline size_t roomNeeded(size_t total) { return total + (total >> 3) + 64; }               // a state's bytes plus bookkeeping slack
inline bool   fitsUnderTotalCap(size_t liveBytes, size_t need, size_t capTotal) { return liveBytes + need <= capTotal; }
inline bool   overCapTableFull(size_t entries) { return entries > kOverCapTableMax; }

// An eviction may drop this group's states: it is not pinned by an Undo, holds a state, and one of them is not shared.
// A use count is read only for a state that is there, and the second only when the first did not decide.
template <class BeforeUsesFn, class AfterUsesFn>
bool groupFreesMemory(bool undone, bool hasBefore, bool hasAfter, BeforeUsesFn&& beforeUses, AfterUsesFn&& afterUses)
{
    if (undone || (!hasBefore && !hasAfter)) return false;
    return (hasBefore && beforeUses() == 1) || (hasAfter && afterUses() == 1);
}

// The rolling snapshot to drop: the largest of those nobody else holds (the first one wins a tie). Offer the devices' snapshots one by
// one in scan order; offer() returns true when this one is the best so far (the caller keeps its pointer). It allocates nothing, and
// bytesOf() is called only for a snapshot that is present with use count 1.
class SnapshotPicker {
public:
    template <class BytesFn>
    bool offer(bool present, long uses, BytesFn&& bytesOf)
    {
        if (!present || uses != 1) return false;
        size_t bytes = bytesOf();
        if (have_ && !(bytes > bestBytes_)) return false;
        have_ = true;
        bestBytes_ = bytes;
        return true;
    }
private:
    bool   have_ = false;
    size_t bestBytes_ = 0;
};

// Cubase's loadPreset does not read an instrument in full when its last state (or the recorded over-cap size of an insert) was over the cap.
bool overCapAtLoad(bool haveDevEntry, size_t lastBytes, bool haveOverCapRecord, size_t overCapRecordBytes, size_t capState);

// ---------------------------------------------------------------------------------------------------------------------
// Per-device switch / echo / snapshot state (the scalar part of vsthistory.cpp's DevInfo, which derives from it)
// ---------------------------------------------------------------------------------------------------------------------

struct DevState {
    uint64_t lastEventMs = 0;
    uint64_t retryAtMs = 0;
    uint64_t ignoreUntilMs = 0;         // after our own apply: echoes of the plug-in are not recorded
    uint64_t applyMs = 0;               // time of our last apply (the echo window slides, but not beyond applyMs + kEchoMaxMs)
    bool     dirty = true;              // state may differ from snap (snap is stale)
    bool     failed = false;            // last capture failed / over cap: not retried until the next edit
    bool     seen = false;              // first-sight log line done
    bool     echoLogged = false;        // a dropped echo of the last restore was logged
    size_t   lastBytes = 0;             // size of the last state read (also when it was over the cap)
    std::unordered_map<uint32_t, float> restored;   // tag -> value right after our last restore (echo test), freed when the window ends
    bool     swPending = false;         // a preset switch was announced, its entry is not committed yet
    bool     swStarted = false;         // its burst of tracked edits began
    bool     inLoad = false;            // Cubase's loadPreset of this device is running: its edits belong to the burst
    bool     insert = false;            // an insert effect (0.3): known to the table only while its editor is open, or briefly around a loadPreset / restore
    bool     editorSeen = false;        // insert: the scan found its editor open (the entry is more than a transient loadPreset / restore one)
    uint64_t swMs = 0;
    uint64_t carMs = 0;                 // 0.4: last restartComponent of a carrier plug-in in the burst that may be a load; 0 = none
    uint64_t carFirstMs = 0;            // first signal of that burst
    uint64_t carIgnoreUntilMs = 0;      // after our own apply, or when the plug-in announced for too long: signals are not looked at
    bool     carNoBeforeLogged = false;
};

// Which stored state a decision picked; the caller owns the state pointers and maps it back.
enum class BeforeSource { None, Exact, Snapshot, SwitchBefore, PreBurst, CarrierBefore };

// ---- echo window --------------------------------------------------------------------------------------------------

inline bool     inEchoWindow(uint64_t now, uint64_t ignoreUntilMs) { return now < ignoreUntilMs; }
bool            isEchoValue(float current, float restored);                   // the plug-in re-sent the value we just restored (|diff| < 1e-5)
uint64_t        echoWindowMs(uint64_t stateBytes);                            // kApplyIgnoreMs + up to kEchoMaxExtraMs for a big state
uint64_t        slideEchoWindow(uint64_t untilMs, uint64_t applyMs, uint64_t now);   // an echo was dropped: keep the window open, but not past applyMs + kEchoMaxMs
inline bool     shouldClearRestored(const DevState& d, uint64_t now) { return !d.restored.empty() && now >= d.ignoreUntilMs; }

// After our own setState of a device (Undo / Redo): snapshot is the restored state, a new echo window opens.
void            markRestored(DevState& d, uint64_t now, uint64_t stateBytes, std::unordered_map<uint32_t, float>&& restored);

// ---- a tracked edit (hkShouldTrack -> noteInstrumentEdit) ----------------------------------------------------------

struct EditNote {
    bool record;            // false: the plug-in's echo of our own restore, not recorded
    bool logEcho;           // first dropped echo of this restore: log it
    bool dropSwitchBefore;  // the pending switch is void (its burst did not start in time): the caller frees its before-state
    bool takePreBurst;      // the caller keeps the settled snapshot as this burst's before-state
};

// tagOf() / currentNormalized() are called only when the echo test needs them (inside the echo window, with restored values).
template <class TagFn, class NormFn>
EditNote noteEdit(DevState& d, uint64_t now, bool haveVal, TagFn&& tagOf, NormFn&& currentNormalized, bool haveSnap, bool havePreBurst)
{
    EditNote n{ true, false, false, false };
    if (inEchoWindow(now, d.ignoreUntilMs)) {
        // Only the plug-in's own re-announcement of the restored values is an echo (same value as right after the
        // restore). Any other edit, in particular the user's, is recorded as normal.
        if (haveVal && !d.restored.empty()) {
            uint32_t tag = tagOf();
            auto it = d.restored.find(tag);
            if (it != d.restored.end()) {
                float cur = currentNormalized();
                if (isEchoValue(cur, it->second)) {
                    d.ignoreUntilMs = slideEchoWindow(d.ignoreUntilMs, d.applyMs, now);   // the echo goes on: keep the window open (bounded)
                    if (!d.echoLogged) {
                        d.echoLogged = true;
                        n.logEcho = true;
                    }
                    n.record = false;
                    return n;
                }
            }
        }
    } else if (!d.restored.empty()) {
        d.restored.clear();
    }
    if (d.swPending && !d.swStarted) {
        if (d.inLoad || now - d.swMs <= kBurstStartMs) {
            d.swStarted = true;
        } else {
            d.swPending = false;                // the switch changed nothing automatable: it has no entry
            n.dropSwitchBefore = true;
        }
    }
    if (!d.dirty && haveSnap && !havePreBurst) n.takePreBurst = true;   // the state this burst starts from
    d.lastEventMs = now;
    d.dirty = true;
    d.failed = false;
    return n;
}

// An edit that Cubase did not record from us (stock value replay of Undo / Redo, loadPreset) made the snapshot stale.
inline void touchDevice(DevState& d, uint64_t now) { d.lastEventMs = now; d.dirty = true; d.failed = false; }

// ---- preset switch trigger (restartComponent / loadPreset -> onSwitchTrigger) -----------------------------------------

enum class TriggerOutcome { Echo, SameBurst, Armed };
struct TriggerResult {
    TriggerOutcome outcome;
    bool           expired;     // an older pending switch timed out: the caller frees its before-state
    BeforeSource   before;      // Armed: Exact (the state read at loadPreset entry), Snapshot (settled, not stale) or None
};
TriggerResult applySwitchTrigger(DevState& d, uint64_t now, bool exact, bool loading, bool haveSnap, bool havePreBurst);

// loadPreset is over (also when it threw): late edits of its burst still count (kBurstStartMs from now), the snapshot is stale.
inline void loadPresetDone(DevState& d, uint64_t now) { d.inLoad = false; d.swMs = now; d.lastEventMs = now; d.dirty = true; }

// postCommit step 2: a pending switch expires, or closes once its burst was committed and History is idle.
enum class PendingStep { NotPending, Expired, Closed, Pending };
PendingStep stepPendingSwitch(DevState& d, uint64_t now, bool historyIdle);

inline bool restartAnnouncesSwitch(int32_t flags) { return (static_cast<uint32_t>(flags) & kRestartValueOrTitle) != 0; }

// ---- groups (attachToSwitch, postCommit, handleHistoryStep) ------------------------------------------------------------

// A change that a switch can attach to: a value change created fresh inside Cubase's commit and bound to a channel.
// The four fields are read through callables, in this order and only as far as needed (they are plain reads of a live Cubase object).
template <class TypeFn, class UndoFn, class RedoFn, class ChannelFn>
bool isFreshValueChange(TypeFn&& type, UndoFn&& undoStateIdx, RedoFn&& redoStateIdx, ChannelFn&& hasChannel)
{
    if (type() != 1) return false;
    if (undoStateIdx() != -1 || redoStateIdx() != -1) return false;
    if (!hasChannel()) return false;
    return true;
}
inline bool isPlugInParamTag(uint32_t tag) { return tag >= kVstParamTagBase; }
// host-level tags of an insert are not plug-in state: never part of a group, never counted. tag() (a read of a live Cubase object) is
// called only for an insert.
template <class TagFn>
bool isHostLevelInsertTag(bool isInsert, TagFn&& tag) { return isInsert && tag() < kVstParamTagBase; }
inline bool announcedSwitch(bool swPending, bool swStarted, uint64_t now, uint64_t swMs) { return swPending && swStarted && now - swMs <= kSwitchExpiryMs; }
// The before-state of a group that opens now: the exact one of an announced switch, else the snapshot as it was when this burst of edits
// began, else (a load candidate waited) the candidate's, else the settled snapshot.
BeforeSource pickGroupBefore(bool announced, bool haveSwBefore, bool havePreBurst, bool carBurst, bool haveCarBefore, bool dirty, bool haveSnap);
// A group is kept when the plug-in announced the switch, or the commit made at least minBurst changes of that instrument.
// minBurst() (an atomic load) is called only for an unannounced group.
template <class MinBurstFn>
bool groupKept(bool announced, int members, MinBurstFn&& minBurst) { return announced || members >= minBurst(); }
// A pass of Undo / Redo over the members of a group starts at the first member called, or when the direction changes.
inline bool startsNewPass(int lastDir, int dir, int calls, int members) { return lastDir != dir || calls >= members; }
// A group whose "after" state may have to be read again because Cubase merged a later burst into its entry.
inline bool mergeCheckApplies(bool hasAfter, bool hasLeader, bool undone) { return hasAfter && hasLeader && !undone; }
inline bool mergedByCubase(int currentRedoIdx, int leaderRedoIdx) { return currentRedoIdx != -1 && currentRedoIdx != leaderRedoIdx; }
// the entry-needs-more-than-one-erase test of an unkept group
inline bool leaderEraseNotEnough(size_t erased, int members) { return erased < static_cast<size_t>(members); }

// ---- rolling snapshots ----------------------------------------------------------------------------------------------

// The device's snapshot should be read now (History idle is the caller's business).
bool     snapshotRefreshDue(const DevState& d, bool haveSnap, uint64_t now);
inline uint64_t captureRetryAtMs(uint64_t now, bool tooBig) { return now + (tooBig ? kCaptureBigBackoffMs : kCaptureFailBackoffMs); }
// A device table entry that must not be freed yet.
bool     deviceEntryBusy(const DevState& d, bool hasCurGroup, uint64_t now);

// ---- periodic work -----------------------------------------------------------------------------------------------------

inline bool pumpDue(uint64_t now, uint64_t lastPumpMs) { return !(now - lastPumpMs < kPumpEveryMs); }
inline bool sweepDue(uint64_t now, uint64_t lastSweepMs) { return now - lastSweepMs >= kSweepEveryMs; }
inline bool scanDue(uint64_t now, uint64_t lastScanMs, bool withInserts) { return now - lastScanMs >= (withInserts ? kScanInsertsEveryMs : kScanEveryMs); }

// ---- load candidates ("carrier" decisions only, not the entry build) -------------------------------------------------

struct CarrierSignal {
    bool         ignored;       // our own apply, an echo window, or a mute: the signal is not looked at
    bool         started;       // first signal of a burst: the caller fixes the before-state
    BeforeSource before;        // PreBurst, Snapshot or None
};
CarrierSignal carrierSignal(DevState& d, uint64_t now, bool havePreBurst, bool haveSnap);

enum class CarrierStep { Idle, GaveUp, Stale, Waiting, Ready };
// One candidate in resolveCarriers: GaveUp (kept announcing: muted for kCarrierMuteMs) and Stale clear carMs; the caller frees the states.
CarrierStep stepCarrierCandidate(DevState& d, uint64_t now);

inline bool carrierDeltaTooSmall(long long delta)       // a state that moved less than kCarrierMinDeltaBytes is not a load
{
    return delta > -static_cast<long long>(kCarrierMinDeltaBytes) && delta < static_cast<long long>(kCarrierMinDeltaBytes);
}
enum class SecondLook { Agree, LookAgain, GiveUp };
// Two looks, one quiet time apart, must agree before the entry is made.
SecondLook judgeSecondLook(bool haveFirstLook, long long sizeFirst, long long sizeAfter, uint64_t now, uint64_t firstMs);
inline uint64_t carrierFirstMsOnRearm(uint64_t firstMs, uint64_t now) { return firstMs ? firstMs : now; }

// ---------------------------------------------------------------------------------------------------------------------
// History tracker: quiet period, idle test, dead / unbound key pruning
// ---------------------------------------------------------------------------------------------------------------------

struct ValueKey {
    uint64_t instanceId;
    int32_t  tag;
    int32_t  pad;
};
static_assert(sizeof(ValueKey) == 16, "ValueKey layout");

inline bool sameKey(const ValueKey& a, const ValueKey& b)
{
    return a.instanceId == b.instanceId && a.tag == b.tag;
}
bool containsKey(const std::vector<ValueKey>& list, const ValueKey& key);

// Cubase's own quiet period (0.3 s, tracker+0x58) since the last change, on Cubase's transport clock.
inline bool quietPeriodElapsed(double nowSec, double lastChangeSec, double quietSec) { return nowSec - lastChangeSec > quietSec; }
// Nothing pending or staged in Cubase's History: no burst of edits is in progress. The three fields of Cubase's project data are
// read in this order and only as far as the answer needs.
template <class PendingStructFn, class PendingSizeFn, class StagedSizeFn>
bool historyIdle(PendingStructFn&& hasPendingStructural, PendingSizeFn&& pendingSize, StagedSizeFn&& stagedSize)
{
    return !hasPendingStructural() && pendingSize() == 0 && stagedSize() == 0;
}
// Pending is empty but live staged keys remain after pruning: flush them through Cubase's commitKey. stagedSize() is read only when
// pending is empty.
template <class PendingSizeFn, class StagedSizeFn>
bool shouldFlushStaged(PendingSizeFn&& pendingSize, StagedSizeFn&& stagedSize) { return pendingSize() == 0 && stagedSize() > 0; }
// Dead keys go at once when a live key is ready to commit (they would wedge or contaminate it), else after the grace window.
inline bool demandPrune(bool hasLivePendingReady, size_t editingCount, bool haveLiveStaged)
{
    return hasLivePendingReady || (editingCount == 0 && haveLiveStaged);
}
inline bool pruneDeadKeyNow(bool demand, bool graceExpired) { return demand || graceExpired; }

struct DeadStamp {
    const void* pd;             // the project data the key was seen in (an opaque id here)
    ValueKey    key;
    uint64_t    firstDeadMs;
};
void clearDeadStampsForProject(std::vector<DeadStamp>& stamps, const void* pd);
void removeDeadStamp(std::vector<DeadStamp>& stamps, const void* pd, const ValueKey& key);
// Records the first-dead timestamp if absent and returns true once the grace period has elapsed (or the table is full).
bool recordAndCheckDeadGrace(std::vector<DeadStamp>& stamps, const void* pd, const ValueKey& key, uint64_t nowMs);
// Drops the stamps of this project whose keys came back (e.g. Project Undo) or disappeared.
void dropReturnedDeadStamps(std::vector<DeadStamp>& stamps, const void* pd, const std::vector<ValueKey>& deadPending, const std::vector<ValueKey>& deadStaged);

} // namespace vhlogic
