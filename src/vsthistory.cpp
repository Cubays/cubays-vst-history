/*
 * VST History — restores MixConsole History recording for VST instrument
 * parameter edits (Instrument / Drum / Sampler tracks and F11 rack instruments).
 *
 * Uses Cubase's own MixConsole History pipeline (gesture merging, 10s coalescing,
 * undo/redo suppression, formatting, and value restoration) via four small detours:
 *   1. MixerHistory::shouldTrack (0x2CF9B10): allow automatable VST parameter edits
 *      (val != nullptr, tag >= 0x1069) on VstCtrlEffect under an ASynthSlot belonging
 *      to a project-mixer VstInstrumentChannel (under "VST Mixer\Channels") or the F11
 *      "VST Instruments" rack folder (when an active output channel exists). Structural
 *      ChangeFollower scopes (val == nullptr) are never altered. Downstream chained hooks
 *      always run first; while a specific ASynthSlot is inside ASynthSlot::setFx on the
 *      calling thread, this detour intentionally overrides stock-positive decisions
 *      (e.g. outgoing tag 0x1002/0x100b teardown edits) and any downstream positive return
 *      for that slot only, leaving all other slots untouched. Since 0.3 a stock-positive answer for an
 *      insert effect (stock already records those) is also passed through noteInstrumentEdit, see below.
 *   2. MixerHistory::GDeviceChange::initFromInstanceId (0x2CF5AF0):
 *      - Case A (all value changes, type == 1, including insert effects and rack synths):
 *        when MixerChannelListener::slot 2 (0x2CF83C0) re-initializes a channel restored
 *        with its saved RuntimeID, Cubase overwrites change->instanceId (+0x30) with the
 *        channel id; restore the original device id from ValueState (+0x148) so coalescing
 *        and formatName continue targeting the device.
 *      - Case B (F11 rack instruments): when initial creation leaves PMixerChannel (+0xD8)
 *        null, bind the slot's first active output VSTSynthChannel via Cubase's own
 *        initFromInstanceId (populating InstanceWeakPtr<PMixerChannel> and registering
 *        MixerChannelListener), then restore change->instanceId (+0x30).
 *   3. ASynthSlot::setFx (0x165A6D0): per-slot, thread-local, SEH-safe (__try/__finally)
 *      suppression while loading/replacing/unloading a synth in that specific slot.
 *      TrackedCallListener::onEnterCallScope (0x2CF73F0) pushes 0 (unsuppressed) and
 *      returns early for ASynthSlot::SetFxScope without creating projData+0x28
 *      (pendingStructuralAction), leaving stack depth at 1 so nested APluginSlot::SetFxCall
 *      (0x2CF7220) also skips projData+0x28; without per-slot suppression, incoming
 *      default-preset bursts and outgoing tag 0x1002 teardown edits leak into history.
 *   4. MixerHistory::TrackedCallListener::commitIdle (0x2CF96E0): after Cubase's own 0.3s
 *      quiet period has elapsed (now - projData+0x20 > tracker+0x58), clean both pending
 *      (projData+0x00) and staged (projData+0x70/+0x50/+0x60) keys across all mixer devices
 *      (instruments, inserts, faders, sends, EQ):
 *      - Unbound F11 rack synth keys (whose last active output was deactivated) are pruned
 *        immediately from pending and staged so commitKey never creates an invisible ghost
 *        change or ghost GDeviceAction (H2 / C1).
 *      - Dead keys (resolveValueKey == nullptr) are pruned immediately on demand whenever
 *        any live key is ready to commit (so a dead key never wedges 0x2CF2A30 line 120 or
 *        contaminates an unrelated action, H1 / C1), and otherwise kept for a 2.0s grace
 *        window so a short Project Undo restoring the track/device with its saved RuntimeID
 *        still commits the edit as stock Cubase does (W-a).
 *
 * 0.2 adds whole-preset Undo / Redo for instruments:
 *   5. VstCtrlInternalEffect::restartComponent (0x2077150) / ::loadPreset (0x206C340): a plug-in announcing
 *      new values / titles, or Cubase loading a preset, marks the instrument as "switching" and takes the
 *      before-state (rolling snapshot, or the exact state at loadPreset entry).
 *   6. GDeviceChange::initFromInstanceId (above) also attaches that before-state to the History entry the
 *      burst commits (side table keyed by the GDeviceChange*); commitIdle (above) also keeps the rolling
 *      snapshots fresh once edits settled and the History tracker is idle.
 *   7. GDeviceChange::doUndo (0x2CF1960) / doRedo (0x2CF15B0), already inside Cubase's SystemCallScope: for
 *      an attached entry the stored state is put back (IComponent::setState + IEditController::
 *      setComponentState / setState + value resync) and Cubase's per-value replay is skipped; any failure
 *      falls back to that replay (0.1 behaviour).
 *   8. GDeviceChange deleting destructor (0x2CEF3B0): attachments die with the entry.
 * States are capped (8 MB each, 128 MB in total; settings capStateBytes / capTotalBytes).
 *
 * 0.3 does the same for insert effects (VST3 and, through Cubase's VST2 wrapper, VST2) on every channel kind that has an
 * "Inserts" folder under "VST Mixer\Channels". Entries, hooks and the Undo / Redo path are the instrument ones (stock already
 * records insert edits); what differs is the device classifier (slot kind 2 under the channel's Inserts folder), the snapshot
 * lifecycle (an insert is read only while its plug-in editor window is open: device attribute "ActionFlags" bit 2, or at
 * Cubase's loadPreset entry), and that the host-level tags below 0x1069 (bypass 0x1002, side-chain 0x100B) never join a group.
 * Setting wholePresetUndoInserts turns the insert part off alone.
 *
 * 0.4 gives a plug-in state change that touches no host parameter (a Kontakt instrument load / unload: nothing automatable
 * changes, so Cubase makes no History entry) an entry of its own, a "carrier": a GDeviceAction + GDeviceChange built the way
 * commitKey (0x2CF2A30) builds them, with the same allocator, constructors, vtables and ValueStates, for one automatable
 * parameter of the plug-in with before == after, titled "<Plug-in> / <what>". The whole before / after states ride on it through
 * the existing Group / StateBlob machinery, so Undo, Redo, multi-step jumps, redo-drop and trim are the stock ones. The trigger is
 * a plug-in's restartComponent(values / titles) while its editor window is open, on a class listed in loadUndoPlugins (default:
 * Kontakt 7 / 8); the entry is made only when, after the plug-in has been quiet for kSettleMs, the state differs from the rolling
 * snapshot by at least kCarrierMinDeltaBytes. Signals are ignored during and after our own setState.
 * 0.3.1: Cubase never frees History entries at project close, so the stored states of an entry (up to 8 MB each) used to outlive
 * the project. States are mod-owned; entries whose device is gone (channel destroyed, project closed) now lose theirs, see
 * sweepGoneDevices. Such an entry falls back to the parameter replay of Cubase.
 */
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <cubays/cubays.h>
#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

// Verified Cubase Pro 16.0.5.174 build, struct offsets, and vtable slots.
constexpr const char* kVerifiedBuild      = "16.0.5.174";
constexpr uint32_t    kVstParamTagBase    = 0x1069; // VstCtrlInternalEffect: tag = paramID + 0x1069

// Verified vtable slots (16.0.5.174)
constexpr size_t kVslotQueryInterface     = 0;      // +0x00  FUnknown::queryInterface(iid, &out)
constexpr size_t kVslotRelease            = 2;      // +0x10  FUnknown::release()
constexpr size_t kVslotIsTypeOf           = 7;      // +0x38  FObject::isTypeOf(const char*, bool)
constexpr size_t kVslotGetParent          = 30;     // +0xF0  FNode::getParent()
constexpr size_t kVslotIsAutomatable      = 47;     // +0x178 Binding::Value::isAutomatable()
constexpr size_t kVslotIsEditing          = 59;     // +0x1D8 Binding::Value::isEditing()
constexpr size_t kVslotRepoGetInstance    = 14;     // +0x70  ChangeFollower::IInstanceRepository::getInstance(uint64)
constexpr size_t kVslotIInstanceGetId     = 3;      // +0x18  ChangeFollower::IInstance::getId()
constexpr size_t kVslotContextGetStudio   = 6;      // +0x30  Lego::Components::Context::getStudio() -> PStudio*
constexpr size_t kVslotContextGetTransp   = 7;      // +0x38  Lego::Components::Context::getTransport() -> ITGTransport*
constexpr size_t kVslotStudioFindDevice   = 43;     // +0x158 PStudio::findDevice(const char* path)
constexpr size_t kVslotTranspGetTimeSec   = 48;     // +0x180 Transport::TGTransport::getTimeSec() -> double
constexpr size_t kVslotHistGetState       = 4;      // +0x20  VstHistoryServiceDefault(+0x10)::getState(&out, int64 idx)
constexpr size_t kVslotStateAsValue       = 5;      // +0x28  Vst::History::IState::asValueState()
constexpr size_t kVslotValStateGetInstId  = 4;      // +0x20  Vst::History::ValueState(+0x10)::getInstanceId()

// Verified field offsets (16.0.5.174)
constexpr size_t kOffValueTag             = 0x24;   // Binding::Value::tag (uint32_t)
constexpr size_t kOffDeviceIInstance      = 0x50;   // PDeviceNode -> ChangeFollower::IInstance subobject
constexpr size_t kOffChangeType           = 0x20;   // GDeviceChange::type (1 = value change)
constexpr size_t kOffChangeInstanceId     = 0x30;   // GDeviceChange::instanceId (uint64_t)
constexpr size_t kOffChangeTag            = 0x38;   // GDeviceChange::tag (uint32_t, value tag of the change)
constexpr size_t kOffChangeChannel        = 0xD8;   // GDeviceChange::InstanceWeakPtr<PMixerChannel> raw ptr
constexpr size_t kOffChangeUndoStateIdx   = 0x148;  // GDeviceChange::undoValueStateIndex (int32_t, -1 before saved)
constexpr size_t kOffVstMixerSynthFolder  = 0x960;  // VSTMixerDevice -> ASlotFolder* ("VST Instruments")
constexpr size_t kOffSynthSlotAudioUnit   = 0x698;  // ASynthSlot -> audio output holder
constexpr size_t kOffAudioUnitOutBegin    = 0x190;  // std::vector<Output*>::begin
constexpr size_t kOffAudioUnitOutEnd      = 0x198;  // std::vector<Output*>::end
constexpr size_t kOffHistHostStateMgr     = 0x18;   // VstHistoryHost -> VstHistoryServiceDefault* (+0x10 iface)
constexpr size_t kOffStateMgrVecBegin     = 0x08;   // std::vector<IState*>::begin (relative to +0x10 iface)
constexpr size_t kOffStateMgrVecEnd       = 0x10;   // std::vector<IState*>::end
constexpr size_t kOffTrackerQuietSec      = 0x58;   // TrackedCallListener::quietPeriodSec (double, 0.3s)
constexpr size_t kOffProjPendingHead      = 0x00;   // ProjectData::pending (std::map<ValueKey, float> _Myhead)
constexpr size_t kOffProjPendingSize      = 0x08;   // ProjectData::pending._Mysize
constexpr size_t kOffProjLastChangeSec    = 0x20;   // ProjectData::lastChangeTimeSec (double)
constexpr size_t kOffProjLastCommitSec    = 0x38;   // ProjectData::lastCommitTimeSec (double): commitKey (0x2CF2A30, line 136 / 671) merges an edit into its previous entry only within the merge window after it
constexpr size_t kOffProjPendingStruct    = 0x28;   // ProjectData::pendingStructuralAction (GDeviceAction*)
constexpr size_t kOffProjBeforeHead       = 0x50;   // ProjectData::stagedBefore (std::map<ValueKey, float>)
constexpr size_t kOffProjAfterHead        = 0x60;   // ProjectData::stagedAfter  (std::map<ValueKey, float>)
constexpr size_t kOffProjStagedHead       = 0x70;   // ProjectData::stagedKeys   (std::set<ValueKey> _Myhead)
constexpr size_t kOffProjStagedSize       = 0x78;   // ProjectData::stagedKeys._Mysize
constexpr size_t kOffRbNodeIsNil          = 0x19;   // MSVC std::_Tree_node::_Isnil
constexpr size_t kOffRbNodeKey            = 0x20;   // MSVC std::_Tree_node::_Myval (ValueKey at +0x20)

// 0.2 whole-preset Undo (16.0.5.174)
constexpr size_t kVslotChildCount         = 31;     // +0xF8  FNode::getChildCount()
constexpr size_t kVslotChildAt            = 32;     // +0x100 FNode::getChild(int)
constexpr size_t kVslotSlotDevice         = 117;    // +0x3A8 ASlot::getDevice() -> VstCtrlEffect*
constexpr size_t kVslotEffectResync       = 177;    // +0x588 VstCtrlInternalEffect title + value resync (1, 1, 0)
constexpr size_t kOffEffectCompHost       = 0x5A8;  // VstCtrlInternalEffect -> component host (+0x28 = IComponent*)
constexpr size_t kOffEffectCtrlHost       = 0x5B0;  // VstCtrlInternalEffect -> controller host (+0x28 = IEditController*)
constexpr size_t kOffHostIface            = 0x28;
constexpr size_t kOffEffectHandler        = 0x480;  // IComponentHandler subobject (restartComponent's `this`)
constexpr size_t kOffEffectPresetName     = 0x9B0;  // VstCtrlInternalEffect -> Binding::StringValue* (preset name, set by loadPreset)
constexpr size_t kOffStringValueText      = 0x40;   // Binding::StringValue -> its FString text
constexpr size_t kOffNodeName             = 0x18;   // PDeviceNode -> FString name ("<class id>-<n>")
constexpr size_t kOffChangeRedoStateIdx   = 0x14C;  // GDeviceChange::redoValueStateIndex (int32_t, -1 on a fresh change; Cubase rewrites it when it merges a later burst)
constexpr size_t kVslotEffectNotify       = 10;     // +0x50 PDeviceNode::notify(int) as loadPreset calls it
constexpr uint32_t kNotifyPresetLoaded    = 0x40E;

// 0.3 insert effects (16.0.5.174)
constexpr size_t   kOffEffectSlotKind     = 0x458;  // VstCtrlInternalEffect -> slot kind copied by APluginSlot::setFx (2 = insert, 8 = synth)
constexpr int32_t  kSlotKindInsert        = 2;
constexpr size_t   kOffChannelInserts     = 0x1620; // VSTChannel -> its "Inserts" ASlotFolder (VSTChannel::initialize 0x2C2B990)
constexpr size_t   kOffDeviceAttrs        = 0x10;   // PDeviceNode -> attribute list holder ("ActionFlags": bit 2 = plug-in editor window open)
constexpr uint64_t kActionFlagEditorOpen  = 2;
constexpr uint64_t kScanInsertsEveryMs    = 1000;   // an insert is picked up this fast after its editor opened

// 0.4 carrier entries (16.0.5.174). Layout of the objects commitKey 0x2CF2A30 builds (lines 0x2CF3312 .. 0x2CF3574).
constexpr size_t   kCarActionSize         = 0x120;  // GDeviceAction
constexpr size_t   kCarChangeSize         = 0x150;  // GDeviceChange
constexpr size_t   kOffChangeText         = 0x40;   // GDeviceChange: FString (value text, filled by formatName)
constexpr size_t   kOffChangeAction       = 0x60;   // GDeviceChange: owning GDeviceAction*
constexpr size_t   kOffActionTitle        = 0x78;   // GAction: FString title
constexpr size_t   kOffActionChanges      = 0x18;   // GAction: change list (IContainer-like subobject; slot 2 = count)
constexpr size_t   kOffHistHostIface      = 0x10;   // VstHistoryHost: its IVstHistoryHost subobject (slot 9 creates a ValueState)
constexpr size_t   kVslotHistMakeValue    = 9;      // IVstHistoryHost::makeValueState(&out, &timeSec, &instanceId, &tag, double)
constexpr size_t   kVslotHistAddState     = 3;      // VstHistoryServiceDefault(+0x10)::addState(&holder) -> index
constexpr size_t   kVslotEffectFindValue  = 59;     // VstCtrlEffect::findValue(int32 tag) -> Binding::Value*
constexpr uint64_t kCarrierMaxWaitMs      = 5000;   // a plug-in that keeps announcing for this long is not loading something
constexpr uint64_t kCarrierMuteMs         = 60000;  // ... and is not asked again for this long
constexpr uint64_t kCarrierApplyIgnoreMs  = 1500;   // after our own setState: the plug-in's late restart events are echoes
constexpr size_t   kCarrierMinDeltaBytes  = 512;    // a state change smaller than this is not a load (Kontakt idle noise: 0 - 1 B; a load: tens of KB)
constexpr uint64_t kSweepEveryMs          = 2000;

constexpr uint32_t kRestartValueOrTitle   = 0x04 | 0x10; // kParamValuesChanged | kParamTitlesChanged
constexpr uint64_t kSettleMs              = 350;    // quiet time before a rolling snapshot is refreshed
constexpr uint64_t kSwitchExpiryMs        = 2000;   // a switch trigger that never became an entry is forgotten
constexpr uint64_t kBurstStartMs          = 300;    // the first tracked edit of a switch must follow its trigger this fast
constexpr uint64_t kApplyIgnoreMs         = 500;    // for this long after our own restore the plug-in's re-sent restored values (and restart events) are echoes
constexpr uint64_t kEchoPerMBms           = 500;    // 0.4.1: the echo window of a restore grows with the state size (a big instrument streams longer) ...
constexpr uint64_t kEchoMaxExtraMs        = 4000;   // ... by at most this much,
constexpr uint64_t kEchoSlideMs           = 500;    // ... and every echo that is dropped keeps it open this long (while they keep coming) ...
constexpr uint64_t kEchoMaxMs             = 10000;  // ... but never longer than this after the restore
constexpr int      kDefaultMinBurstChanges = 2;     // an entry of one commit with at least this many parameter changes of one instrument is a switch even if never announced (setting wholeStateMinParams)
constexpr size_t kOffValueIface           = 0x10;   // Binding::Value -> IValue subobject
constexpr size_t kVslotValueGetNorm       = 28;     // +0xE0 IValue::getNormalized() -> float (as the probe reads it)
constexpr uint64_t kCaptureFailBackoffMs  = 5000;
constexpr uint64_t kCaptureBigBackoffMs   = 60000;
constexpr uint64_t kScanEveryMs           = 3000;
constexpr size_t   kDefaultCapStateBytes  = 8u << 20;   // per state (component + controller)
constexpr size_t   kDefaultCapTotalBytes  = 128u << 20; // all live states of this mod

constexpr size_t   kMaxRackOutputsToScan  = 256;
constexpr size_t   kMaxPendingNodesToScan = 4096;
constexpr size_t   kMaxParentHops         = 16;
constexpr size_t   kMaxSetFxDepth         = 32;
constexpr size_t   kMaxDeadStamps         = 256;
constexpr uint64_t kDeadKeyGraceMs        = 2000;   // Idle grace after 0.3s quiet period before pruning lone dead key (W-a)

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

struct DeadStamp {
    const void* pd;
    ValueKey    key;
    uint64_t    firstDeadMs;
};

using ShouldTrackFn        = uint8_t   (__fastcall*)(void* dev, void* val);
using InitFromInstanceIdFn = void      (__fastcall*)(void* change, uint64_t instanceId);
using SynthSetFxFn         = uintptr_t (__fastcall*)(void* synthSlot, void* params);
using CommitIdleFn         = void      (__fastcall*)(void* tracker);
using GetProjectDataFn     = void*     (__fastcall*)(void* tracker);
using ResolveValueKeyFn    = void*     (__fastcall*)(const ValueKey* key);
using ErasePendingKeyFn    = uint8_t   (__fastcall*)(void* mapPtr, const ValueKey* key);
using EraseStagedRangeFn   = size_t    (__fastcall*)(void* setPtr, const void* const range[2]);
using CommitKeyFn          = void      (__fastcall*)(void* tracker, const ValueKey* key);
using InstanceRepoFn       = void*     (__fastcall*)();
using GetOutputChannelFn   = void*     (__fastcall*)(void* synthSlot, int32_t outputIndex);
using LegoComponentsFn     = void*     (__fastcall*)();
using VstHistoryHostFn     = void*     (__fastcall*)();
using ChangeStepFn         = uint64_t  (__fastcall*)(void* change);
using ChangeDtorFn         = void*     (__fastcall*)(void* change, uint32_t flags);
using RestartComponentFn   = int32_t   (__fastcall*)(void* handler, int32_t flags);
using LoadPresetFn         = uint64_t  (__fastcall*)(void* effect, void* stream, void* name, void* a4, void* a5);
using FindAttributeFn      = void*     (__fastcall*)(void* attrListHolder, const char* name);   // 0x1616100: FAttributes lookup by name
using AttributeIntFn       = uint64_t  (__fastcall*)(void* attribute);                           // 0x3A9B960: its integer value
using CarAllocFn           = void*     (__fastcall*)(size_t);
using CarThisFn            = void      (__fastcall*)(void* obj);                                 // ctors, formatName, commitStep, pushToUndoManager
using CarAppendFn          = void      (__fastcall*)(void* action, void* target, char flag);
using CarSetTitleFn        = void      (__fastcall*)(void* action, const char16_t* text);

const CuHost*        g_H                    = nullptr;
std::atomic<bool>    g_active               { false };

// Per-thread stack of ASynthSlot* currently executing ASynthSlot::setFx (H4 + W2).
thread_local void*   g_setFxSlots[kMaxSetFxDepth]{};
thread_local size_t  g_setFxDepth           = 0;

// UI-thread-only table tracking when dead pending/staged keys were first observed past quiet period (W-a).
// Never touched off the UI thread (including CubaysModExit, R2-N2). Stamps for inactive projects stay until
// those projects become active again and are rescanned; bounded to kMaxDeadStamps (overflow prunes immediately, R2-N3).
std::vector<DeadStamp> g_deadStamps;

ShouldTrackFn        g_origShouldTrack      = nullptr;
InitFromInstanceIdFn g_origInitFromInstId   = nullptr;
SynthSetFxFn         g_origSynthSetFx       = nullptr;
CommitIdleFn         g_origCommitIdle       = nullptr;
GetProjectDataFn     g_getProjectData       = nullptr;
ResolveValueKeyFn    g_resolveValueKey      = nullptr;
ErasePendingKeyFn    g_erasePendingKey      = nullptr;
EraseStagedRangeFn   g_eraseStagedRange     = nullptr;
CommitKeyFn          g_commitKey            = nullptr;
InstanceRepoFn       g_instanceRepository   = nullptr;
GetOutputChannelFn   g_getOutputChannel     = nullptr;
LegoComponentsFn     g_legoComponents       = nullptr;
VstHistoryHostFn     g_vstHistoryHost       = nullptr;
ChangeStepFn         g_origDoUndo           = nullptr;
ChangeStepFn         g_origDoRedo           = nullptr;
ChangeDtorFn         g_origChangeDtor       = nullptr;
RestartComponentFn   g_origRestartComponent = nullptr;
LoadPresetFn         g_origLoadPreset       = nullptr;
FindAttributeFn      g_findAttribute        = nullptr;   // optional (found by byte pattern): without it inserts are not covered
AttributeIntFn       g_attributeInt         = nullptr;
const void*          g_fobjectIid           = nullptr;
void* const*         g_vstMixerPtr          = nullptr;

// 0.4: what building a History entry needs (symbols of our block in symbols.cpp, vtables by RTTI). g_carrierOk = all found.
struct CarrierApi {
    CarAllocFn    alloc = nullptr;
    CarThisFn     actionCtor = nullptr, changeBaseCtor = nullptr, fstringCtor = nullptr;
    CarThisFn     member68 = nullptr, member88 = nullptr, memberA8 = nullptr, memberC8 = nullptr, member108 = nullptr;
    CarThisFn     formatName = nullptr, commitStep = nullptr, pushToUndo = nullptr;
    CarAppendFn   append = nullptr;
    CarSetTitleFn setTitle = nullptr;
    const void*   vtChange0 = nullptr;      // GDeviceChange vtable at +0
    const void*   vtChange10 = nullptr;     // ... at +0x10 (IGActionTarget)
    const void*   vtFString = nullptr;
};
CarrierApi           g_car;
bool                 g_carrierOk            = false;     // carrier entries available (any failed prerequisite turns only this part off)
bool                 g_applying             = false;     // UI thread: inside our own setState (its restart / edit signals are echoes)

// Host executable section ranges for bounded vtable slot validation (D1).
struct CodeRange { uintptr_t begin, end; };
CodeRange            g_codeRanges[16]{};
size_t               g_codeRangeCount       = 0;

template <class R, class... Args>
inline R vcall(void* obj, size_t slot, Args... args)
{
    auto vt = *reinterpret_cast<void* const*>(obj);
    auto fn = reinterpret_cast<R(__fastcall*)(void*, Args...)>(reinterpret_cast<void* const*>(vt)[slot]);
    return fn(obj, args...);
}

inline bool isTypeOf(void* obj, const char* cls)
{
    return obj && vcall<uint8_t>(obj, kVslotIsTypeOf, cls, static_cast<uint8_t>(1)) != 0;
}

void initHostCodeRanges()
{
    g_codeRangeCount = 0;
    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return;
    auto base = reinterpret_cast<uintptr_t>(exe);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections && g_codeRangeCount < 16; ++i, ++sec) {
        if (sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            uintptr_t b = base + sec->VirtualAddress;
            uintptr_t e = b + sec->Misc.VirtualSize;
            g_codeRanges[g_codeRangeCount++] = { b, e };
        }
    }
}

bool isHostCodeAddr(uintptr_t a)
{
    for (size_t i = 0; i < g_codeRangeCount; ++i) {
        if (a >= g_codeRanges[i].begin && a < g_codeRanges[i].end)
            return true;
    }
    return false;
}

size_t vtableSlotCount(const void* vt)
{
    if (!vt) return 0;
    const auto* entries = reinterpret_cast<const uintptr_t*>(vt);
    size_t n = 0;
    while (n < 1024 && isHostCodeAddr(entries[n]))
        ++n;
    return n;
}

bool checkVtableSlot(const void* vt, size_t slot, const char* what, CuLogLevel lvl = CU_LOG_ERROR)
{
    if (!vt) {
        g_H->log(g_H, lvl, "vtable missing for %s", what);
        return false;
    }
    size_t slots = vtableSlotCount(vt);
    if (slot >= slots) {
        g_H->log(g_H, lvl, "vtable %s slot %zu out of bounds (vtable has %zu slots)", what, slot, slots);
        return false;
    }
    uintptr_t fn = reinterpret_cast<const uintptr_t*>(vt)[slot];
    if (!isHostCodeAddr(fn)) {
        g_H->log(g_H, lvl, "vtable %s slot %zu (%p) is outside host code", what, slot, (void*)fn);
        return false;
    }
    uint8_t b0 = *reinterpret_cast<const uint8_t*>(fn);
    if (b0 == 0x00 || b0 == 0xCC) {
        g_H->log(g_H, lvl, "vtable %s slot %zu (%p) does not hold a valid host function", what, slot, (void*)fn);
        return false;
    }
    return true;
}

inline bool isSlotInSetFx(const void* slot)
{
    if (!slot || g_setFxDepth == 0) return false;
    for (size_t i = 0; i < g_setFxDepth; ++i) {
        if (g_setFxSlots[i] == slot)
            return true;
    }
    return false;
}

// Active project's "VST Mixer\Channels" PDeviceNode (matches 0x2CF9B10 lines 103-109, W1).
void* activeMixerChannelsNode()
{
    if (!g_legoComponents) return nullptr;
    void* ctx = g_legoComponents();
    if (!ctx) return nullptr;
    void* studio = vcall<void*>(ctx, kVslotContextGetStudio);
    if (!studio) return nullptr;
    return vcall<void*>(studio, kVslotStudioFindDevice, "VST Mixer\\Channels");
}

// Cubase's own monotonic clock in seconds (matches 0x2CF96E0 lines 20-23, W-a).
bool getCubaseClockSec(double& outSec)
{
    if (!g_legoComponents) return false;
    void* ctx = g_legoComponents();
    if (!ctx) return false;
    void* transp = vcall<void*>(ctx, kVslotContextGetTransp);
    if (!transp) return false;
    outSec = vcall<double>(transp, kVslotTranspGetTimeSec);
    return true;
}

bool isUnderNode(void* node, void* ancestor)
{
    if (!node || !ancestor) return false;
    void* cur = node;
    for (size_t hop = 0; hop < kMaxParentHops && cur; ++hop) {
        if (cur == ancestor)
            return true;
        cur = vcall<void*>(cur, kVslotGetParent);
    }
    return false;
}

// Returns VSTMixerDevice's "VST Instruments" ASlotFolder (F11 rack), or nullptr if unavailable.
void* rackSynthFolder()
{
    if (!g_vstMixerPtr) return nullptr;
    void* mixer = *g_vstMixerPtr;
    if (!mixer) return nullptr;
    return *reinterpret_cast<void* const*>(static_cast<const char*>(mixer) + kOffVstMixerSynthFolder);
}

// Read-only lookup of the first active output PMixerChannel* for a rack ASynthSlot.
// Uses ASynthSlot::getOutputChannel (0x16562B0), never ASynthSlot::vslot 144 (0x1654F00),
// because vslot 144 allocates a new mixer channel when the requested output is inactive.
void* findActiveRackOutputChannel(void* synthSlot)
{
    if (!synthSlot || !g_getOutputChannel) return nullptr;
    void* audioUnit = *reinterpret_cast<void* const*>(static_cast<const char*>(synthSlot) + kOffSynthSlotAudioUnit);
    if (!audioUnit) return nullptr;

    uintptr_t begin = *reinterpret_cast<const uintptr_t*>(static_cast<const char*>(audioUnit) + kOffAudioUnitOutBegin);
    uintptr_t end   = *reinterpret_cast<const uintptr_t*>(static_cast<const char*>(audioUnit) + kOffAudioUnitOutEnd);
    if (end <= begin) return nullptr;

    size_t count = (end - begin) / sizeof(void*);
    if (count > kMaxRackOutputsToScan) count = kMaxRackOutputsToScan;

    for (size_t i = 0; i < count; ++i) {
        void* ch = g_getOutputChannel(synthSlot, static_cast<int32_t>(i));
        if (ch && isTypeOf(ch, "PMixerChannel"))
            return ch;
    }
    return nullptr;
}

// Resolves a ChangeFollower instanceId to a borrowed FObject* (matching 0x2CF5AF0 lines 18-30).
void* resolveDeviceByInstanceId(uint64_t instanceId)
{
    if (!instanceId || !g_instanceRepository || !g_fobjectIid) return nullptr;
    void* repo = g_instanceRepository();
    if (!repo) return nullptr;
    void* inst = vcall<void*>(repo, kVslotRepoGetInstance, instanceId);
    if (!inst) return nullptr;

    void* obj = nullptr;
    vcall<int32_t>(inst, kVslotQueryInterface, g_fobjectIid, &obj);
    if (!obj) return nullptr;
    if (vcall<uint32_t>(obj, kVslotRelease) == 0)
        return nullptr;
    return obj;
}

// True if instanceId resolves to an F11 rack VstCtrlEffect that currently has no active output channel (H2 / C1).
bool isUnboundRackDevice(uint64_t instanceId)
{
    void* dev = resolveDeviceByInstanceId(instanceId);
    if (!dev || !isTypeOf(dev, "VstCtrlEffect"))
        return false;
    void* parent = vcall<void*>(dev, kVslotGetParent);
    if (!parent || !isTypeOf(parent, "ASynthSlot"))
        return false;
    void* gp = vcall<void*>(parent, kVslotGetParent);
    void* rackFolder = rackSynthFolder();
    if (!gp || !rackFolder || gp != rackFolder)
        return false;
    return findActiveRackOutputChannel(parent) == nullptr;
}

// Reads the original device instanceId recorded in Vst::History::ValueState for a GDeviceChange (W3).
uint64_t lookupValueStateInstanceId(int32_t stateIdx)
{
    if (stateIdx < 0 || !g_vstHistoryHost) return 0;
    void* host = g_vstHistoryHost();
    if (!host) return 0;
    void* stateMgr = *reinterpret_cast<void* const*>(static_cast<const char*>(host) + kOffHistHostStateMgr);
    if (!stateMgr) return 0;

    // Bounds-check VstHistoryServiceDefault's std::vector<IState*> before calling vslot 4 (0x2CF4C20).
    uintptr_t begin = *reinterpret_cast<const uintptr_t*>(static_cast<const char*>(stateMgr) + kOffStateMgrVecBegin);
    uintptr_t end   = *reinterpret_cast<const uintptr_t*>(static_cast<const char*>(stateMgr) + kOffStateMgrVecEnd);
    if (end <= begin) return 0;
    size_t count = (end - begin) / sizeof(void*);
    if (static_cast<size_t>(stateIdx) >= count) return 0;

    void* stateHolder = nullptr;
    vcall<void*>(stateMgr, kVslotHistGetState, &stateHolder, static_cast<int64_t>(stateIdx));
    if (!stateHolder) return 0;

    uint64_t instId = 0;
    void* valState = vcall<void*>(stateHolder, kVslotStateAsValue);
    if (valState) {
        const uint64_t* pId = vcall<const uint64_t*>(valState, kVslotValStateGetInstId);
        if (pId) instId = *pId;
    }
    vcall<uint32_t>(stateHolder, kVslotRelease);
    return instId;
}

// In-order successor in an MSVC std::_Tree node (matches 0x2CF96E0 lines 46-66).
const void* const* rbNextNode(const void* const* cur)
{
    const auto* right = reinterpret_cast<const void* const*>(cur[2]);
    if (reinterpret_cast<const char*>(right)[kOffRbNodeIsNil] == 0) {
        cur = right;
        while (reinterpret_cast<const char*>(cur[0])[kOffRbNodeIsNil] == 0)
            cur = reinterpret_cast<const void* const*>(cur[0]);
        return cur;
    }
    const auto* par = reinterpret_cast<const void* const*>(cur[1]);
    while (reinterpret_cast<const char*>(par)[kOffRbNodeIsNil] == 0 &&
           cur == reinterpret_cast<const void* const*>(par[2])) {
        cur = par;
        par = reinterpret_cast<const void* const*>(par[1]);
    }
    return par;
}

// Collects all ValueKeys from an MSVC std::map/std::set RB-tree (non-mutating in-order walk).
void collectTreeKeys(const void* treeHeadPtr, uint64_t treeSize, std::vector<ValueKey>& out)
{
    if (!treeHeadPtr || treeSize == 0) return;
    const auto* head = reinterpret_cast<const void* const*>(treeHeadPtr);
    const auto* cur  = reinterpret_cast<const void* const*>(head[0]); // leftmost
    size_t limit = (treeSize < kMaxPendingNodesToScan) ? static_cast<size_t>(treeSize) : kMaxPendingNodesToScan;
    for (size_t visited = 0; cur && cur != head && visited < limit; ++visited) {
        const char* node = reinterpret_cast<const char*>(cur);
        if (node[kOffRbNodeIsNil] != 0) break;
        ValueKey k{};
        k.instanceId = *reinterpret_cast<const uint64_t*>(node + kOffRbNodeKey);
        k.tag        = *reinterpret_cast<const int32_t*>(node + kOffRbNodeKey + 8);
        out.push_back(k);
        cur = rbNextNode(cur);
    }
}

// Removes a key from all three staged containers: stagedKeys (+0x70, std::set<ValueKey>, 0x30-byte nodes),
// stagedBefore (+0x50, std::map<ValueKey, float>), and stagedAfter (+0x60, std::map<ValueKey, float>) (C1).
// Note (R2-D1): g_eraseStagedRange (0x2CEF9F0) is actually DirtyNode's int64-tree _Erase_range (called at
// 0x2CF3FF2 in 0x2CF3DC0); Cubase never erases a single staged key itself. Reusing it on +0x70 is safe on
// Cubase 16.0.5.174 because it only touches _Tree_node_base links, calls 0x1A57D40 (commitKey's own +0x70
// clear) for full-tree erase, or unlinks via 0x16F37A0 and frees via 0x3B9AFFC -> CRT free without reading
// value bytes or invoking destructors. Re-check 0x2CEF9F0 first on any future Cubase build before bumping kVerifiedBuild.
void eraseStagedKey(char* pd, const ValueKey& key)
{
    if (!pd) return;

    if (g_eraseStagedRange) {
        void* setPtr = pd + kOffProjStagedHead;
        const auto* head = *reinterpret_cast<const void* const* const*>(setPtr);
        uint64_t sz = *reinterpret_cast<const uint64_t*>(pd + kOffProjStagedSize);
        if (head && sz > 0) {
            const auto* cur = reinterpret_cast<const void* const*>(head[0]);
            size_t limit = (sz < kMaxPendingNodesToScan) ? static_cast<size_t>(sz) : kMaxPendingNodesToScan;
            for (size_t visited = 0; cur && cur != head && visited < limit; ++visited) {
                const char* node = reinterpret_cast<const char*>(cur);
                if (node[kOffRbNodeIsNil] != 0) break;
                const auto* next = rbNextNode(cur);
                ValueKey nk{};
                nk.instanceId = *reinterpret_cast<const uint64_t*>(node + kOffRbNodeKey);
                nk.tag        = *reinterpret_cast<const int32_t*>(node + kOffRbNodeKey + 8);
                if (sameKey(nk, key)) {
                    const void* range[2] = { cur, next };
                    g_eraseStagedRange(setPtr, range);
                    break;
                }
                cur = next;
            }
        }
    }

    if (g_erasePendingKey) {
        g_erasePendingKey(pd + kOffProjBeforeHead, &key);
        g_erasePendingKey(pd + kOffProjAfterHead, &key);
    }
}

bool containsKey(const std::vector<ValueKey>& list, const ValueKey& key)
{
    for (const auto& k : list) {
        if (sameKey(k, key))
            return true;
    }
    return false;
}

void clearDeadStampsForProject(const void* pd)
{
    size_t w = 0;
    for (size_t r = 0; r < g_deadStamps.size(); ++r) {
        if (g_deadStamps[r].pd != pd)
            g_deadStamps[w++] = g_deadStamps[r];
    }
    g_deadStamps.resize(w);
}

void removeDeadStamp(const void* pd, const ValueKey& key)
{
    size_t w = 0;
    for (size_t r = 0; r < g_deadStamps.size(); ++r) {
        if (g_deadStamps[r].pd != pd || !sameKey(g_deadStamps[r].key, key))
            g_deadStamps[w++] = g_deadStamps[r];
    }
    g_deadStamps.resize(w);
}

// Records first-dead timestamp if absent and returns true once the grace period has elapsed (W-a).
bool recordAndCheckDeadGrace(const void* pd, const ValueKey& key, uint64_t nowMs)
{
    for (const auto& s : g_deadStamps) {
        if (s.pd == pd && sameKey(s.key, key))
            return (nowMs - s.firstDeadMs) >= kDeadKeyGraceMs;
    }
    if (g_deadStamps.size() >= kMaxDeadStamps)
        return true; // bounded table overflow: prune immediately
    g_deadStamps.push_back({ pd, key, nowMs });
    return false;
}

// Plain-C SEH wrapper: MSVC /EHsc does not run C++ destructors during Win32 SEH unwinding (H4).
uintptr_t callSynthSetFxGuarded(void* synthSlot, void* params)
{
    bool pushed = false;
    if (synthSlot) {
        if (g_setFxDepth < kMaxSetFxDepth) {
            g_setFxSlots[g_setFxDepth++] = synthSlot;
            pushed = true;
        } else {
            static std::atomic<bool> s_depthWarned{ false };
            if (!s_depthWarned.exchange(true, std::memory_order_relaxed) && g_H) {
                g_H->log(g_H, CU_LOG_WARN,
                         "ASynthSlot::setFx nesting depth reached %zu; suppressing skipped for slot %p",
                         kMaxSetFxDepth, synthSlot);
            }
        }
    }
    uintptr_t ret = 0;
    __try {
        ret = g_origSynthSetFx(synthSlot, params);
    } __finally {
        if (pushed && g_setFxDepth > 0)
            --g_setFxDepth;
    }
    return ret;
}

// ======================= 0.2: whole-preset Undo for instruments =======================
// Data flow:
//   * g_devs: per instrument (by ChangeFollower instance id, never a raw pointer) a rolling snapshot of the
//     last settled plug-in state (IComponent + IEditController getState + Cubase's preset name), refreshed
//     once the device's edits settled (kSettleMs, nothing pending in Cubase's History tracker). A failed
//     capture keeps the last good snapshot but marks it stale; an over-cap instrument is not re-read until
//     it is edited again. Snapshots of instruments that left the active project are freed by the scan.
//   * Trigger (0.2, optional since 0.2.1): restartComponent with value / title flags, or Cubase's loadPreset
//     (exact state at its entry), on an instrument. It opens ONE pending switch per burst (a plug-in that
//     restarts often does not extend or freeze it). The burst must start with a tracked edit within
//     kBurstStartMs (or inside loadPreset); otherwise (kit / IR switch, nothing automatable changed) the
//     pending switch is dropped and can never reach a later, unrelated entry. An ANNOUNCED switch keeps its
//     whole state at any size.
//   * Generic rule (0.2.1): the trigger is not required. Every instrument keeps `preBurst`, its snapshot as it was
//     when the current burst of edits began (taken at the first edit). The first fresh change
//     of an instrument in a commit opens a provisional group with that before-state; when the commit is over
//     the group is kept if the plug-in announced the switch or the commit created at least wholeStateMinParams
//     changes of that instrument, else it is dropped (an ordinary knob edit keeps the stock value replay and
//     costs no getState). So it does not matter whether the plug-in announces before, after, or never.
//   * hkInitFromInstanceId: only inside Cubase's commit, only for a freshly created change (undo / redo
//     value-state index still -1), the first change of the switching device opens a Group; its other
//     changes of the same commit join it. Re-binding of existing changes never attaches.
//   * After the commit (postCommit) the group's "after" state is read at once (that IS the state after the
//     burst; it also becomes the snapshot). If Cubase merged a later burst into the same entry (redo value
//     state index of the group's first change changed) the after state is read again.
//   * Undo / Redo (doUndo / doRedo hooks, already inside Cubase's SystemCallScope): the first member of a
//     group called in a pass puts the stored state back (setState + resync + preset name). Cubase's own
//     deferred value replay is NOT skipped: it runs at the next Idle in call order (latest wins per
//     parameter), so several Undos / Redos in a row always end in the state the user navigated to, and the
//     stored states never contain effects of entries that are still on the other stack.
//   * Undone groups are pinned (their after state is needed for Redo); eviction only drops groups that are
//     currently "done", so no entry is ever worse than 0.1 because of the caps.
//   * Anything that cannot be done (device gone, other plug-in instance or class, plug-in error) falls back
//     to Cubase's parameter replay, i.e. 0.1 behaviour.
// Tables are guarded by g_mx and never held across calls into Cubase or the plug-in. They are heap
// allocated and never destroyed (no static-destruction order problems at process exit).

enum class InstKind { None, Track, Rack, Insert };

InstKind classifyInstrument(void* dev)
{
    if (!dev || !isTypeOf(dev, "VstCtrlEffect")) return InstKind::None;
    void* parent = vcall<void*>(dev, kVslotGetParent);
    if (!parent || !isTypeOf(parent, "ASynthSlot")) return InstKind::None;
    void* gp = vcall<void*>(parent, kVslotGetParent);
    if (!gp) return InstKind::None;
    if (isTypeOf(gp, "VstInstrumentChannel")) {
        void* channelsNode = activeMixerChannelsNode();
        return (channelsNode && isUnderNode(gp, channelsNode)) ? InstKind::Track : InstKind::None;
    }
    void* rackFolder = rackSynthFolder();
    if (rackFolder && gp == rackFolder && findActiveRackOutputChannel(parent) != nullptr)
        return InstKind::Rack;
    return InstKind::None;
}

inline uint64_t deviceId(void* dev)
{
    return vcall<uint64_t>(static_cast<char*>(dev) + kOffDeviceIInstance, kVslotIInstanceGetId);
}

bool readableMem(const void* p, size_t n)
{
    if (!p) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(p, &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
    auto end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return reinterpret_cast<uintptr_t>(p) + n <= end;
}

bool g_insertsOk = false;   // 0.3 prerequisites found at start (attribute functions, APluginSlot / VSTChannel vtables): else no insert is ever classified

// 0.3: a plug-in in an "Inserts" folder of a channel under "VST Mixer\Channels" (any channel kind that has one: audio,
// instrument / drum / sampler, group, FX, input / output bus, F11 rack output channels). The chain is effect -> APluginSlot
// -> ASlotFolder -> VSTChannel; the folder must be the channel's own Inserts folder (channel+0x1620), which leaves out
// the Strips modules, EQ / input filter / panner (same effect class, other folders), sends and Control Room.
// `channelsNode` may be passed in by a caller that classifies many devices.
InstKind classifyInsert(void* dev, void* channelsNode = nullptr)
{
    if (!g_insertsOk || !dev || !isTypeOf(dev, "VstCtrlInternalEffect")) return InstKind::None;
    // the object is a VstCtrlInternalEffect (checked above) and the build is pinned: its +0x458 and the channel's +0x1620 are plain fields
    if (*reinterpret_cast<const int32_t*>(static_cast<const char*>(dev) + kOffEffectSlotKind) != kSlotKindInsert) return InstKind::None;
    void* slot = vcall<void*>(dev, kVslotGetParent);
    if (!slot || !isTypeOf(slot, "APluginSlot") || isTypeOf(slot, "ASynthSlot")) return InstKind::None;
    void* folder = vcall<void*>(slot, kVslotGetParent);
    if (!folder || !isTypeOf(folder, "ASlotFolder")) return InstKind::None;
    void* ch = vcall<void*>(folder, kVslotGetParent);
    if (!ch || !isTypeOf(ch, "VSTChannel")) return InstKind::None;
    if (*reinterpret_cast<void* const*>(static_cast<const char*>(ch) + kOffChannelInserts) != folder) return InstKind::None;
    if (!channelsNode) channelsNode = activeMixerChannelsNode();
    return (channelsNode && isUnderNode(ch, channelsNode)) ? InstKind::Insert : InstKind::None;
}

// Instrument (track / rack) or insert effect.
InstKind classifyDevice(void* dev)
{
    InstKind k = classifyInstrument(dev);
    return k != InstKind::None ? k : classifyInsert(dev);
}

// The device's plug-in editor window is open ("ActionFlags" bit 2, set by "MsgWindowized", cleared by "Before Close";
// the flag Cubase's own plug-in undo reads in 0x29BE410). False when the two lookup functions were not found.
bool sehEditorOpen(void* dev, bool* open)
{
    __try {
        void* attr = g_findAttribute(static_cast<char*>(dev) + kOffDeviceAttrs, "ActionFlags");
        *open = attr && (g_attributeInt(attr) & kActionFlagEditorOpen) != 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool editorOpen(void* dev)
{
    if (!dev || !g_findAttribute || !g_attributeInt) return false;
    bool open = false;
    return sehEditorOpen(dev, &open) && open;
}

// Text of a Steinberg::FString at `fstr` (vtable, buffer at +8, length / wide flag at +0x10), as a wide string.
bool readFString(const void* fstr, std::wstring& out)
{
    out.clear();
    if (!fstr || !readableMem(fstr, 0x18)) return false;
    const char* p = static_cast<const char*>(fstr);
    const void* buf = *reinterpret_cast<void* const*>(p + 0x08);
    uint32_t flags = *reinterpret_cast<const uint32_t*>(p + 0x10);
    uint32_t len = flags & 0x3FFFFFFF;
    if (!buf || len == 0) return true;
    if (len > 4096) return false;
    if (flags & 0x40000000) {
        if (!readableMem(buf, len * sizeof(wchar_t))) return false;
        out.assign(static_cast<const wchar_t*>(buf), len);
    } else {
        if (!readableMem(buf, len)) return false;
        int n = MultiByteToWideChar(CP_ACP, 0, static_cast<const char*>(buf), static_cast<int>(len), nullptr, 0);
        out.resize(n > 0 ? n : 0);
        if (n > 0) MultiByteToWideChar(CP_ACP, 0, static_cast<const char*>(buf), static_cast<int>(len), out.data(), n);
    }
    return true;
}

// Plug-in class id of an instrument device: its node name is "<32 hex class id>-<instance>".
std::string deviceClassId(void* dev)
{
    std::wstring w;
    if (!readFString(static_cast<const char*>(dev) + kOffNodeName, w)) return std::string();
    std::string s;
    for (wchar_t c : w) {
        if (c == L'-' || s.size() >= 32) break;
        s.push_back(static_cast<char>(c < 128 ? c : '?'));
    }
    return s;
}

std::atomic<size_t> g_liveBytes{ 0 };   // bytes held by all live StateBlobs

struct StateBlob {
    std::vector<uint8_t> comp, ctrl;
    const void*  compPtr = nullptr;     // IComponent* the state was read from
    uint64_t     devId   = 0;
    std::string  cls;                   // plug-in class id (identity check besides the pointer)
    std::wstring name;                  // Cubase's preset name of the effect (header), if readable
    bool         hasName = false;
    double       readMs = 0.0;          // time the two getState calls took
    size_t       accounted = 0;
    size_t bytes() const { return comp.capacity() + ctrl.capacity(); }
    void seal() { comp.shrink_to_fit(); ctrl.shrink_to_fit(); accounted = bytes(); g_liveBytes.fetch_add(accounted); }
    ~StateBlob() { g_liveBytes.fetch_sub(accounted); }
};
using BlobPtr = std::shared_ptr<StateBlob>;

struct Group {
    uint64_t    devId = 0;
    BlobPtr     before, after;
    bool        announced = false;      // the plug-in announced the switch (restartComponent) or Cubase loaded the preset: kept at any size
    void*       leader = nullptr;       // first member; nulled when it dies
    int         leaderRedoIdx = -1;     // its redo value-state index when `after` was read (merge detection)
    int         members = 0;            // live GDeviceChanges that belong to it
    int         calls = 0;              // members called in the current Undo / Redo pass
    int         lastDir = 0;            // 1 undo, 2 redo
    bool        undone = false;         // whole state "before" is currently applied: `after` is needed for Redo
    bool        retitle = false;        // 0.4: the entry is Cubase's own for a load of a loadUndoPlugins plug-in: its title becomes "<Plug-in> / Sound change"
    bool        carBurst = false;       // 0.4: a load candidate of the device was waiting when the group opened; if the group is kept it is that load's entry
};
using GroupPtr = std::shared_ptr<Group>;

struct DevInfo {
    BlobPtr  snap;                      // last settled state
    BlobPtr  preBurst;                  // `snap` as it was when the current burst of edits began (before-state of an unannounced switch)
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
    BlobPtr  swBefore;
    uint64_t carMs = 0;                 // 0.4: last restartComponent of a carrier plug-in in the burst that may be a load; 0 = none
    uint64_t carFirstMs = 0;            // first signal of that burst
    uint64_t carIgnoreUntilMs = 0;      // after our own apply, or when the plug-in announced for too long: signals are not looked at
    BlobPtr  carBefore;                 // the state the burst started from (fresh snapshot at its first signal); empty = no entry possible
    BlobPtr  carRead;                   // first look at the plug-in's state after the quiet time; the entry is made when a second look, one quiet time later, agrees
    bool     carNoBeforeLogged = false;
    GroupPtr curGroup;                  // group being filled by the commit that is running now
    std::weak_ptr<Group> latest;        // newest group of this device
    std::string cls;
};

std::mutex&                              g_mx         = *new std::mutex;
std::unordered_map<uint64_t, DevInfo>&   g_devs       = *new std::unordered_map<uint64_t, DevInfo>;
std::unordered_map<void*, GroupPtr>&     g_changes    = *new std::unordered_map<void*, GroupPtr>;
std::vector<GroupPtr>&                   g_groups     = *new std::vector<GroupPtr>;       // oldest first
std::vector<uint64_t>&                   g_groupDevs  = *new std::vector<uint64_t>;       // devices that opened a (provisional) group in this commit
std::unordered_map<uint64_t, size_t>&    g_overCapIns = *new std::unordered_map<uint64_t, size_t>;   // insert id -> state size that was over the per-state cap (the table entry of an insert is short-lived)
std::unordered_set<uint64_t>&            g_seenInserts = *new std::unordered_set<uint64_t>;          // inserts whose class id was logged
std::atomic<DWORD>                       g_uiThread{ 0 };
std::atomic<bool>                        g_enabled{ true };         // master switch (settings)
std::atomic<bool>                        g_insertsEnabled{ true };  // settings: wholePresetUndoInserts (insert effects only)
std::atomic<int>                         g_minBurst{ kDefaultMinBurstChanges };   // settings: wholeStateMinParams
bool                                     g_inCommit = false;        // UI thread: inside hkCommitIdle
bool                                     g_anyPending = false;      // UI thread hint: some device has swPending
std::vector<std::string>                 g_optOut;                  // lower-case class id substrings (settings)
std::atomic<bool>                        g_carrierEnabled{ true };  // settings: loadUndo (carrier entries)
std::vector<std::string>                 g_carrierList;             // lower-case class id substrings of the plug-ins that get carrier entries (settings: loadUndoPlugins)
const char* const                        kDefaultCarrierPlugins[] = { "5653544e694b37", "5653544e694b38" };   // Kontakt 7, Kontakt 8: class ids "VSTNiK7kontakt 7" / "VSTNiK8kontakt 8" (only 8 measured)
uint64_t                                 g_lastSweepMs = 0;
size_t                                   g_capState = kDefaultCapStateBytes;
size_t                                   g_capTotal = kDefaultCapTotalBytes;
uint64_t                                 g_settingsReadMs = 0;
uint64_t                                 g_lastPumpMs = 0;
uint64_t                                 g_lastScanMs = 0;
using SetStringFn = void (__fastcall*)(void* stringValue, const wchar_t* text);
SetStringFn                              g_setString = nullptr;    // Binding::StringValue::setString (optional)

inline bool onUiThread()
{
    DWORD ui = g_uiThread.load(std::memory_order_acquire);
    return ui != 0 && ui == GetCurrentThreadId();
}

bool readSetting(const char* key, std::string& out)
{
    char buf[512] = {};
    int n = g_H->settingGet(g_H, key, buf, sizeof buf);
    if (n < 0) return false;
    out = buf;
    return true;
}

std::string lowerTrim(std::string s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '"')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '"' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    s = s.substr(b, e - b);
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

size_t sizeSetting(const char* keyBytes, const char* keyMb, size_t def)
{
    std::string v;
    if (keyBytes && readSetting(keyBytes, v)) {
        unsigned long long n = std::strtoull(v.c_str(), nullptr, 10);
        if (n > 0) return static_cast<size_t>(n);
    }
    if (keyMb && readSetting(keyMb, v)) {
        unsigned long long n = std::strtoull(v.c_str(), nullptr, 10);
        if (n > 0) return static_cast<size_t>(n) << 20;
    }
    return def;
}

// Settings (Settings > Mods, or settings\vst-history.json): wholePresetUndo (bool), optOutPlugins (class id
// substrings, comma separated), wholeStateMinParams, capStateMB / capTotalMB, and for tests capStateBytes / capTotalBytes.
// settingGet reads the file on every call, so this is rate limited (maxAgeMs) and runs on the UI thread.
void refreshSettings(uint64_t now, uint64_t maxAgeMs)
{
    if (g_settingsReadMs != 0 && now - g_settingsReadMs < maxAgeMs) return;
    g_settingsReadMs = now;
    std::string v;
    bool en = true;
    if (readSetting("wholePresetUndo", v)) {
        std::string t = lowerTrim(v);
        en = !(t == "false" || t == "0" || t == "off" || t == "no");
    }
    bool insEn = true;
    if (readSetting("wholePresetUndoInserts", v)) {
        std::string t = lowerTrim(v);
        insEn = !(t == "false" || t == "0" || t == "off" || t == "no");
    }
    if (insEn != g_insertsEnabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: whole-preset Undo for insert effects %s (settings)", insEn ? "on" : "off");
    g_insertsEnabled.store(insEn);
    std::vector<std::string> opt;
    if (readSetting("optOutPlugins", v)) {
        std::string cur;
        for (char c : v + ",") {
            if (c == ',' || c == ';' || c == ' ' || c == '\n') {
                std::string t = lowerTrim(cur);
                if (!t.empty()) opt.push_back(t);
                cur.clear();
            } else cur.push_back(c);
        }
    }
    bool carEn = true;
    if (readSetting("loadUndo", v)) {
        std::string t = lowerTrim(v);
        carEn = !(t == "false" || t == "0" || t == "off" || t == "no");
    }
    if (carEn != g_carrierEnabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: History entries for plug-in loads %s (settings)", carEn ? "on" : "off");
    g_carrierEnabled.store(carEn);
    std::vector<std::string> car;
    if (readSetting("loadUndoPlugins", v)) {        // file only; present = replaces the default list (empty = none)
        std::string cur;
        for (char c : v + ",") {
            if (c == ',' || c == ';' || c == ' ' || c == '\n') {
                std::string t = lowerTrim(cur);
                if (!t.empty()) car.push_back(t);
                cur.clear();
            } else cur.push_back(c);
        }
    } else {
        for (const char* d : kDefaultCarrierPlugins) car.push_back(d);
    }
    if (car != g_carrierList)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: %zu plug-in class id fragment%s get a History entry for loads", car.size(), car.size() == 1 ? "" : "s");
    g_carrierList = std::move(car);
    int minBurst = kDefaultMinBurstChanges;
    if (readSetting("wholeStateMinParams", v)) {
        long n = std::strtol(v.c_str(), nullptr, 10);
        if (n >= 1 && n <= 64) minBurst = static_cast<int>(n);
    }
    if (minBurst != g_minBurst.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: an unannounced burst needs %d parameter changes to carry a whole state", minBurst);
    g_minBurst.store(minBurst);
    size_t cs = sizeSetting("capStateBytes", "capStateMB", kDefaultCapStateBytes);
    size_t ct = sizeSetting("capTotalBytes", "capTotalMB", kDefaultCapTotalBytes);
    if (cs != g_capState || ct != g_capTotal)
        g_H->log(g_H, CU_LOG_INFO, "preset undo caps: %zu B per state, %zu B total", cs, ct);
    if (en != g_enabled.load())
        g_H->log(g_H, CU_LOG_INFO, "preset undo: whole-preset Undo %s (settings)", en ? "on" : "off");
    if (opt != g_optOut) {
        g_H->log(g_H, CU_LOG_INFO, "preset undo: opt-out list has %zu entr%s", opt.size(), opt.size() == 1 ? "y" : "ies");
    }
    g_capState = cs;
    g_capTotal = ct;
    g_optOut = std::move(opt);
    g_enabled.store(en);
}

bool classOptedOut(const std::string& clsLower)
{
    for (const auto& o : g_optOut)
        if (!o.empty() && clsLower.find(o) != std::string::npos) return true;
    return false;
}

bool classGetsCarrier(const std::string& clsLower)
{
    for (const auto& o : g_carrierList)
        if (!o.empty() && clsLower.find(o) != std::string::npos) return true;
    return false;
}

// Master switch + per-plug-in opt-out for one device (class id taken from the node name).
bool wholeStateAllowed(void* dev, bool insert = false)
{
    if (!g_enabled.load()) return false;
    if (insert && !g_insertsEnabled.load()) return false;
    if (g_optOut.empty()) return true;
    return !classOptedOut(lowerTrim(deviceClassId(dev)));
}

// Frees memory until `need` more bytes fit under the total cap: oldest groups that are "done" first (they fall
// back to parameter-only Undo), then snapshots (largest first). Groups that are currently undone are pinned.
// Only blobs that nobody else shares really free memory, so others are left alone.
bool makeRoomLocked(size_t need)
{
    auto fits = [&] { return g_liveBytes.load() + need <= g_capTotal; };
    for (size_t i = 0; !fits() && i < g_groups.size(); ++i) {
        Group& g = *g_groups[i];
        if (g.undone || (!g.before && !g.after)) continue;
        bool frees = (g.before && g.before.use_count() == 1) || (g.after && g.after.use_count() == 1);
        if (!frees) continue;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: total cap %zu B reached (%zu B live), dropping states of the oldest entry (dev %llx)",
                 g_capTotal, g_liveBytes.load(), static_cast<unsigned long long>(g.devId));
        g.before.reset();
        g.after.reset();
    }
    while (!fits()) {
        DevInfo* big = nullptr;
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (d.snap && d.snap.use_count() == 1 && (!big || d.snap->bytes() > big->snap->bytes())) big = &d;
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

// IBStream over a byte vector (read / write / seek), as plug-ins expect from a host stream.
class MemStream final : public IBStream {
public:
    std::vector<uint8_t> data;
    int64 pos = 0;
    int32 refCnt = 1;

    tresult PLUGIN_API queryInterface(const TUID _iid, void** obj) override
    {
        if (!obj) return kInvalidArgument;
        if (FUnknownPrivate::iidEqual(_iid, INLINE_UID_OF(FUnknown)) ||
            FUnknownPrivate::iidEqual(_iid, INLINE_UID_OF(IBStream))) {
            addRef();
            *obj = static_cast<IBStream*>(this);
            return kResultOk;
        }
        *obj = nullptr;
        return kNoInterface;
    }
    uint32 PLUGIN_API addRef() override { return static_cast<uint32>(InterlockedIncrement(reinterpret_cast<LONG*>(&refCnt))); }
    uint32 PLUGIN_API release() override { return static_cast<uint32>(InterlockedDecrement(reinterpret_cast<LONG*>(&refCnt))); }

    tresult PLUGIN_API read(void* buffer, int32 numBytes, int32* numBytesRead) override
    {
        if (numBytesRead) *numBytesRead = 0;
        if (!buffer || numBytes < 0) return kInvalidArgument;
        if (pos < 0 || static_cast<size_t>(pos) >= data.size()) return kResultOk;
        size_t n = std::min(data.size() - static_cast<size_t>(pos), static_cast<size_t>(numBytes));
        if (n > 0) std::memcpy(buffer, data.data() + pos, n);
        pos += static_cast<int64>(n);
        if (numBytesRead) *numBytesRead = static_cast<int32>(n);
        return kResultOk;
    }
    tresult PLUGIN_API write(void* buffer, int32 numBytes, int32* numBytesWritten) override
    {
        if (numBytesWritten) *numBytesWritten = 0;
        if (!buffer || numBytes < 0 || pos < 0) return kInvalidArgument;
        size_t endPos = static_cast<size_t>(pos) + static_cast<size_t>(numBytes);
        if (endPos > data.size()) data.resize(endPos);
        if (numBytes > 0) std::memcpy(data.data() + pos, buffer, static_cast<size_t>(numBytes));
        pos = static_cast<int64>(endPos);
        if (numBytesWritten) *numBytesWritten = numBytes;
        return kResultOk;
    }
    tresult PLUGIN_API seek(int64 offset, int32 mode, int64* result) override
    {
        int64 next = pos;
        if (mode == kIBSeekSet) next = offset;
        else if (mode == kIBSeekCur) next = pos + offset;
        else if (mode == kIBSeekEnd) next = static_cast<int64>(data.size()) + offset;
        else return kInvalidArgument;
        if (next < 0) next = 0;
        pos = next;
        if (result) *result = pos;
        return kResultOk;
    }
    tresult PLUGIN_API tell(int64* outPos) override
    {
        if (!outPos) return kInvalidArgument;
        *outPos = pos;
        return kResultOk;
    }
};

// Plug-in calls behind SEH: a fault inside a plug-in must not take Cubase down with a half-applied state.
// (Plain functions without C++ objects so __try is legal under /EHsc.)
bool sehCompGetState(IComponent* c, IBStream* s, int32_t* r)  { __try { *r = c->getState(s); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehCtrlGetState(IEditController* c, IBStream* s, int32_t* r) { __try { *r = c->getState(s); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehCompSetState(IComponent* c, IBStream* s, int32_t* r)  { __try { *r = c->setState(s); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehCtrlSetCompState(IEditController* c, IBStream* s, int32_t* r) { __try { *r = c->setComponentState(s); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehCtrlSetState(IEditController* c, IBStream* s, int32_t* r) { __try { *r = c->setState(s); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehResync(void* dev)
{
    __try { vcall<uint64_t>(dev, kVslotEffectResync, static_cast<uint8_t>(1), static_cast<uint8_t>(1), static_cast<uint8_t>(0)); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehRun(void (*fn)(void*), void* ctx) { __try { fn(ctx); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; } }
bool sehNotifyPreset(void* dev)
{
    __try { vcall<void>(dev, kVslotEffectNotify, static_cast<int32_t>(kNotifyPresetLoaded)); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool sehSetString(void* sv, const wchar_t* text)
{
    __try { g_setString(sv, text); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct ParamReadCtx { IEditController* ec; std::unordered_map<uint32_t, float>* out; };
void readParamsImpl(void* p)
{
    auto* c = static_cast<ParamReadCtx*>(p);
    int32 n = c->ec->getParameterCount();
    if (n > 20000) n = 20000;
    for (int32 i = 0; i < n; ++i) {
        ParameterInfo pi{};
        if (c->ec->getParameterInfo(i, pi) != kResultOk) continue;
        (*c->out)[pi.id + kVstParamTagBase] = static_cast<float>(c->ec->getParamNormalized(pi.id));
    }
}

// The effect's component / controller, after bounded checks (pinned build offsets).
bool plugInterfaces(void* dev, IComponent*& comp, IEditController*& ec)
{
    comp = nullptr; ec = nullptr;
    if (!dev || !isTypeOf(dev, "VstCtrlInternalEffect")) return false;
    const char* d = static_cast<const char*>(dev);
    void* ch = *reinterpret_cast<void* const*>(d + kOffEffectCompHost);
    void* eh = *reinterpret_cast<void* const*>(d + kOffEffectCtrlHost);
    if (!readableMem(ch, kOffHostIface + sizeof(void*)) || !readableMem(eh, kOffHostIface + sizeof(void*))) return false;
    comp = *reinterpret_cast<IComponent* const*>(static_cast<const char*>(ch) + kOffHostIface);
    ec   = *reinterpret_cast<IEditController* const*>(static_cast<const char*>(eh) + kOffHostIface);
    if (!comp || !ec || !readableMem(comp, sizeof(void*)) || !readableMem(ec, sizeof(void*))) { comp = nullptr; ec = nullptr; return false; }
    void* vc = *reinterpret_cast<void* const*>(comp);
    void* ve = *reinterpret_cast<void* const*>(ec);
    // IComponent::getState is slot 13, IEditController::getState slot 7 (pure VST3 ABI).
    if (!readableMem(vc, 14 * sizeof(void*)) || !readableMem(ve, 8 * sizeof(void*))) { comp = nullptr; ec = nullptr; return false; }
    return true;
}

// Cubase's preset-name value of the effect (the plug-in window header follows it), see 0x206C340.
void* presetNameValue(void* dev)
{
    void* sv = *reinterpret_cast<void* const*>(static_cast<const char*>(dev) + kOffEffectPresetName);
    return (sv && readableMem(sv, kOffStringValueText + 0x18)) ? sv : nullptr;
}

// getState of component + controller (+ preset name). nullptr + tooBig=true when over the per-state cap or
// when it cannot be made to fit under the total cap.
BlobPtr captureState(void* dev, uint64_t id, bool* tooBig)
{
    if (tooBig) *tooBig = false;
    IComponent* comp = nullptr; IEditController* ec = nullptr;
    if (!plugInterfaces(dev, comp, ec)) return nullptr;
    MemStream cs, es;
    int32_t r1 = -1, r2 = -1;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    if (!sehCompGetState(comp, &cs, &r1) || r1 != kResultOk) return nullptr;
    if (!sehCtrlGetState(ec, &es, &r2) || r2 != kResultOk) es.data.clear();
    QueryPerformanceCounter(&t1);
    size_t total = cs.data.size() + es.data.size();
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it != g_devs.end()) it->second.lastBytes = total;
    }
    if (total > g_capState) {
        if (tooBig) *tooBig = true;
        {   // a real per-state overflow (not a total-cap failure): the next Cubase preset load of this insert does not read it in full
            std::lock_guard<std::mutex> lk(g_mx);
            if (g_overCapIns.size() > 1024) g_overCapIns.clear();
            g_overCapIns[id] = total;
        }
        g_H->log(g_H, CU_LOG_INFO, "preset undo: state of dev %llx is %zu B, over the per-state cap %zu B: no whole-state Undo for it until a later read of it fits the cap",
                 static_cast<unsigned long long>(id), total, g_capState);
        return nullptr;
    }
    {   // it fits the per-state cap: forget an earlier overflow (whatever the total cap says next)
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_overCapIns.empty()) g_overCapIns.erase(id);
    }
    if (!makeRoom(total + (total >> 3) + 64)) {
        if (tooBig) *tooBig = true;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: state of dev %llx (%zu B) does not fit under the total cap %zu B",
                 static_cast<unsigned long long>(id), total, g_capTotal);
        return nullptr;
    }
    auto b = std::make_shared<StateBlob>();
    b->comp = std::move(cs.data);
    b->ctrl = std::move(es.data);
    b->compPtr = comp;
    b->devId = id;
    b->cls = deviceClassId(dev);
    if (void* sv = presetNameValue(dev))
        b->hasName = readFString(static_cast<const char*>(sv) + kOffStringValueText, b->name);
    b->seal();
    double ms = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
    b->readMs = ms;
    if (ms > 30.0)
        g_H->log(g_H, CU_LOG_WARN, "preset undo: getState of dev %llx took %.1f ms (%zu B)", static_cast<unsigned long long>(id), ms, total);
    return b;
}

// Puts a stored state back: component, controller (both calls), Cubase's value resync, then the preset name
// (header) the way loadPreset does. Refuses another plug-in instance or class.
bool applyState(void* dev, const StateBlob& b, double* msOut, std::unordered_map<uint32_t, float>* restoredOut)
{
    IComponent* comp = nullptr; IEditController* ec = nullptr;
    if (!plugInterfaces(dev, comp, ec) || comp != b.compPtr) return false;
    if (!b.cls.empty() && deviceClassId(dev) != b.cls) return false;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
    MemStream s1; s1.data = b.comp;
    int32_t r = -1;
    if (!sehCompSetState(comp, &s1, &r) || r != kResultOk) return false;   // nothing changed yet: caller falls back
    MemStream s2; s2.data = b.comp;
    sehCtrlSetCompState(ec, &s2, &r);
    if (!b.ctrl.empty()) { MemStream s3; s3.data = b.ctrl; sehCtrlSetState(ec, &s3, &r); }
    sehResync(dev);
    if (b.hasName && g_setString) {
        if (void* sv = presetNameValue(dev)) {
            std::wstring cur;
            if (readFString(static_cast<const char*>(sv) + kOffStringValueText, cur) && cur != b.name) {
                sehSetString(sv, b.name.c_str());
                sehNotifyPreset(dev);
            }
        }
    }
    if (restoredOut) {          // the restored parameter values: the echo test of noteInstrumentEdit
        ParamReadCtx ctx{ ec, restoredOut };
        if (!sehRun(readParamsImpl, &ctx)) restoredOut->clear();
    }
    QueryPerformanceCounter(&t1);
    if (msOut) *msOut = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
    return true;
}

// An edit that Cubase did not record from us (stock value replay of Undo / Redo, loadPreset) made the
// snapshot of this instrument stale. Never creates an entry.
void touchDev(uint64_t id)
{
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(id);
    if (it == g_devs.end()) return;
    it->second.lastEventMs = GetTickCount64();
    it->second.dirty = true;
    it->second.failed = false;
    it->second.preBurst.reset();
}

// Called from hkShouldTrack when an instrument parameter edit would be accepted: returns false for echoes
// of our own restore (a plug-in reacting asynchronously to setState must not record entries or clear Redo).
// Also notes the edit: stale snapshot, and the first edit after a switch trigger starts (or voids) its burst.
bool noteInstrumentEdit(void* dev, void* val)
{
    if (!onUiThread()) return true;   // Cubase 16.0.5.174 never calls shouldTrack with a value off the UI thread (it posts "EditFromPlugNotInUI")
    uint64_t id = deviceId(dev);
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    DevInfo& d = g_devs[id];
    if (now < d.ignoreUntilMs) {
        // Only the plug-in's own re-announcement of the restored values is an echo (same value as right after the
        // restore). Any other edit, in particular the user's, is recorded as normal.
        if (val && !d.restored.empty()) {
            uint32_t tag = *reinterpret_cast<const uint32_t*>(static_cast<const char*>(val) + kOffValueTag);
            auto it = d.restored.find(tag);
            if (it != d.restored.end()) {
                float cur = vcall<float>(static_cast<char*>(val) + kOffValueIface, kVslotValueGetNorm);
                if (std::fabs(cur - it->second) < 1e-5f) {
                    uint64_t slid = std::max(d.ignoreUntilMs, now + kEchoSlideMs);       // the echo goes on: keep the window open (bounded)
                    d.ignoreUntilMs = std::min(slid, std::max(d.ignoreUntilMs, d.applyMs + kEchoMaxMs));
                    if (!d.echoLogged) {
                        d.echoLogged = true;
                        g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx re-sent restored values after the restore; not recorded in History",
                                 static_cast<unsigned long long>(id));
                    }
                    return false;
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
            d.swBefore.reset();
        }
    }
    if (!d.dirty && d.snap && !d.preBurst) d.preBurst = d.snap;   // the state this burst starts from
    d.lastEventMs = now;
    d.dirty = true;
    d.failed = false;
    return true;
}

// restartComponent(values / titles) or loadPreset on an instrument or insert: a preset switch may follow. One pending
// switch per burst. exact != null (loadPreset path): the state read at loadPreset entry, else the snapshot
// (only if it is not stale).
void onSwitchTrigger(uint64_t id, const std::string& cls, const BlobPtr& exact, bool loading, bool insert)
{
    uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mx);
    DevInfo& d = g_devs[id];
    if (insert) d.insert = true;
    if (d.cls.empty()) d.cls = cls;
    if (!exact && now < d.ignoreUntilMs) return;     // echo of our own apply
    if (d.swPending && now - d.swMs > kSwitchExpiryMs) { d.swPending = false; d.swBefore.reset(); }
    if (d.swPending && !exact) return;               // same burst (a plug-in restarting often does not extend it)
    d.swPending = true;
    d.swStarted = false;
    d.inLoad = loading;
    d.swMs = now;
    d.swBefore = exact ? exact : ((d.snap && !d.dirty) ? d.snap : BlobPtr());
    if (!exact && d.preBurst) d.swStarted = true;    // edits first, announcement after: the burst is already running (its before-state is `preBurst`)
    if (!d.lastEventMs || exact) d.lastEventMs = now;
    d.dirty = true;
    g_anyPending = true;
}

// Wraps GDeviceChange creation: the first change of a switching device in a commit opens a group.
// Only fresh changes (value-state indices still -1) created inside Cubase's commit qualify; re-binding of
// existing changes (MixerChannelListener, Project Undo) never attaches.
void attachToSwitch(void* change)
{
    if (!change || !onUiThread() || !g_inCommit) return;
    char* c = static_cast<char*>(change);
    if (*reinterpret_cast<const int32_t*>(c + kOffChangeType) != 1) return;
    if (*reinterpret_cast<const int32_t*>(c + kOffChangeUndoStateIdx) != -1 ||
        *reinterpret_cast<const int32_t*>(c + kOffChangeRedoStateIdx) != -1) return;
    if (*reinterpret_cast<void* const*>(c + kOffChangeChannel) == nullptr) return;
    uint64_t devId = *reinterpret_cast<const uint64_t*>(c + kOffChangeInstanceId);
    uint64_t now = GetTickCount64();
    bool needGroup, isInsert;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(devId);
        if (it == g_devs.end()) return;
        needGroup = !it->second.curGroup;
        isInsert = it->second.insert;
    }
    // host-level tags (bypass 0x1002, side-chain 0x100B) are not plug-in state: never part of a group, never counted
    if (isInsert && *reinterpret_cast<const uint32_t*>(c + kOffChangeTag) < kVstParamTagBase) return;
    if (needGroup) {        // master switch and opt-out list apply to every path, announced or not
        void* dev = resolveDeviceByInstanceId(devId);
        if (!dev || !wholeStateAllowed(dev, isInsert)) return;
    }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(devId);
        if (it == g_devs.end()) return;
        DevInfo& d = it->second;
        if (g_changes.count(change)) return;
        // 0.4: Cubase makes an entry of its own for this burst (the load changed host parameters): no carrier entry on top of it.
        // The load candidate's before-state (fresh at the plug-in's first announcement) serves this entry when the plug-in announced
        // early and loaded for longer than kBurstStartMs (Kontakt: a lone restartComponent, about a second of loading, then the burst).
        // The candidate stays alive here: whether this group is the load itself (kept: postCommit retitles it and ends the candidate) or
        // only a knob edit that happened while the carrier waited (dropped there: the candidate goes on and still makes its entry) is
        // known only after the commit.
        bool carBurst = d.carMs != 0 && g_carrierOk;
        BlobPtr carBefore = d.carBefore;
        if (!d.curGroup) {
            // Before-state: the exact one of the announced switch, else the snapshot as it was when this burst of edits began
            // (the announcement may come after the edits, or never), else the settled snapshot.
            bool announced = d.swPending && d.swStarted && now - d.swMs <= kSwitchExpiryMs;
            BlobPtr before = (announced && d.swBefore) ? d.swBefore : d.preBurst;
            // the first look of the candidate may have published a half-loaded state as the snapshot: the state before the load is the
            // candidate's before-state (fresh at the plug-in's announcement), unless the exact one of an announced switch exists
            if (carBurst && carBefore && !(announced && d.swBefore)) before = carBefore;
            if (!before && !d.dirty) before = d.snap;
            if (!before) return;
            auto g = std::make_shared<Group>();
            g->devId = devId;
            g->before = before;
            g->announced = announced;
            g->carBurst = carBurst;
            g->leader = change;
            d.curGroup = g;
            d.latest = g;
            g_groups.push_back(g);
            g_groupDevs.push_back(devId);
        }
        d.curGroup->members++;
        g_changes[change] = d.curGroup;
    }
}

// Forget a GDeviceChange that Cubase frees (also when the project closes or the undo stack is cleared).
void forgetChange(void* change)
{
    uint64_t devId = 0;
    size_t held = 0;
    bool freed = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (g_changes.empty()) return;
        auto it = g_changes.find(change);
        if (it == g_changes.end()) return;
        GroupPtr g = it->second;
        g_changes.erase(it);
        if (g->leader == change) g->leader = nullptr;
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

// Restores the whole state for one Undo (dir 1) or Redo (dir 2) pass of a group. false = nothing done.
bool runWholeState(Group& g, int dir)
{
    void* dev = resolveDeviceByInstanceId(g.devId);
    InstKind kind = dev ? classifyDevice(dev) : InstKind::None;
    if (kind == InstKind::None || !wholeStateAllowed(dev, kind == InstKind::Insert)) return false;
    BlobPtr target;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        target = (dir == 1) ? g.before : g.after;
    }
    if (!target) return false;
    double ms = 0.0;
    std::unordered_map<uint32_t, float> restored;
    bool applied;
    {   // the restart / edit events the plug-in sends while it takes the state (and shortly after) are echoes of this restore
        struct ApplyScope { ApplyScope() { g_applying = true; } ~ApplyScope() { g_applying = false; } } scope;
        applied = applyState(dev, *target, &ms, &restored);
    }
    if (!applied) {
        g_H->log(g_H, CU_LOG_WARN, "preset undo: applying the stored state of dev %llx failed, using Cubase's value replay",
                 static_cast<unsigned long long>(g.devId));
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g.undone = (dir == 1);
        // an insert whose editor is closed has no table entry: it gets one for the echo window (the scan frees it afterwards)
        auto it = (kind == InstKind::Insert) ? g_devs.try_emplace(g.devId).first : g_devs.find(g.devId);
        if (kind == InstKind::Insert) it->second.insert = true;
        if (it != g_devs.end()) {
            DevInfo& d = it->second;
            d.snap = target;
            d.preBurst.reset();
            d.dirty = false;
            d.failed = false;
            d.swPending = false;
            d.swBefore.reset();
            d.lastEventMs = GetTickCount64();
            uint64_t bytes = target->comp.size() + target->ctrl.size();
            uint64_t echoMs = kApplyIgnoreMs + std::min<uint64_t>(kEchoMaxExtraMs, bytes * kEchoPerMBms / (1u << 20));
            d.applyMs = d.lastEventMs;
            d.ignoreUntilMs = d.lastEventMs + echoMs;
            d.carIgnoreUntilMs = d.lastEventMs + std::max<uint64_t>(kCarrierApplyIgnoreMs, echoMs);
            d.carMs = 0;
            d.carBefore.reset();
            d.carRead.reset();
            d.echoLogged = false;
            d.restored = std::move(restored);
        }
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: %s applied whole state of dev %llx (%zu + %zu B) in %.1f ms",
             dir == 1 ? "Undo" : "Redo", static_cast<unsigned long long>(g.devId), target->comp.size(), target->ctrl.size(), ms);
    return true;
}

// Undo / Redo of a GDeviceChange. Members of a group: the first one called in a pass puts the whole state
// back; Cubase's own (deferred, call-ordered) value replay always runs afterwards for every member.
// Carrier entries went off at runtime: no candidate may stay behind (a waiting candidate holds the snapshot refresh of its device back).
void clearCarrierCandidates()
{
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& kv : g_devs) { DevInfo& d = kv.second; d.carMs = 0; d.carBefore.reset(); d.carRead.reset(); }
}

// An Undo / Redo (of any entry of any device) makes every pending load candidate void: its before-state is the state from before that step,
// and the carrier it would push after the step would clear the Redo stack and, when undone, re-apply the step that was undone.
void dropCarrierCandidates()
{
    std::vector<uint64_t> dropped;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!d.carMs) continue;
            d.carMs = 0; d.carBefore.reset(); d.carRead.reset();
            d.dirty = true; d.preBurst.reset();
            dropped.push_back(kv.first);
        }
    }
    for (uint64_t id : dropped)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: an Undo / Redo ran while dev %llx waited to see whether its state change was a load: that load gets no History entry",
                 static_cast<unsigned long long>(id));
}

uint64_t handleHistoryStep(void* change, int dir, ChangeStepFn orig)
{
    if (!g_active.load(std::memory_order_acquire) || !change) return orig(change);
    if (g_carrierOk && onUiThread()) dropCarrierCandidates();
    char* c = static_cast<char*>(change);
    GroupPtr g;
    bool startPass = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_changes.empty()) {
            auto it = g_changes.find(change);
            if (it != g_changes.end()) {
                g = it->second;
                if (g->lastDir != dir || g->calls >= g->members) {
                    g->calls = 0; g->lastDir = dir; startPass = true;
                }
                ++g->calls;
            }
        }
    }
    if (!g) {
        // not ours: the stock replay makes any snapshot of this instrument stale
        if (*reinterpret_cast<const int32_t*>(c + kOffChangeType) == 1)
            touchDev(*reinterpret_cast<const uint64_t*>(c + kOffChangeInstanceId));
        return orig(change);
    }
    if (startPass) {
        bool done = onUiThread() && *reinterpret_cast<void* const*>(c + kOffChangeChannel) != nullptr && runWholeState(*g, dir);
        if (!done) touchDev(g->devId);      // value replay only: the plug-in state no longer matches the snapshot
    }
    return orig(change);
}

void __fastcall hkInitFromInstanceId(void* change, uint64_t instanceId);

// Instruments of the active project and the F11 rack get a table entry; entries whose device is gone, is
// not an instrument of the active project any more, or is opted out lose their snapshot. Insert effects (0.3) get an
// entry only while their plug-in editor is open (or while a switch / restore of them is settling).
void scanDevices(bool withInserts)
{
    std::vector<uint64_t> found, foundInserts;
    auto add = [&](void* slot) {
        if (!slot || !isTypeOf(slot, "ASynthSlot")) return;
        void* dev = vcall<void*>(slot, kVslotSlotDevice);
        if (!dev || classifyInstrument(dev) == InstKind::None) return;
        found.push_back(deviceId(dev));
    };
    void* channels = activeMixerChannelsNode();
    if (channels) {
        int32_t n = vcall<int32_t>(channels, kVslotChildCount);
        if (n > 4096) n = 4096;
        for (int32_t i = 0; i < n; ++i) {
            void* ch = vcall<void*>(channels, kVslotChildAt, i);
            if (!ch) continue;
            if (isTypeOf(ch, "VstInstrumentChannel")) {
                int32_t m = vcall<int32_t>(ch, kVslotChildCount);
                if (m > 64) m = 64;
                for (int32_t j = 0; j < m; ++j) add(vcall<void*>(ch, kVslotChildAt, j));
            }
            // 0.3: inserts, only those whose plug-in editor is open (the rolling snapshot exists only then)
            if (!withInserts || !isTypeOf(ch, "VSTChannel")) continue;
            void* folder = *reinterpret_cast<void* const*>(static_cast<const char*>(ch) + kOffChannelInserts);   // ch is a VSTChannel (checked)
            if (!folder || !isTypeOf(folder, "ASlotFolder")) continue;
            int32_t m = vcall<int32_t>(folder, kVslotChildCount);
            if (m > 32) m = 32;
            for (int32_t j = 0; j < m; ++j) {
                void* slot = vcall<void*>(folder, kVslotChildAt, j);
                if (!slot || !isTypeOf(slot, "APluginSlot")) continue;
                void* dev = vcall<void*>(slot, kVslotSlotDevice);
                if (!dev || classifyInsert(dev, channels) != InstKind::Insert || !editorOpen(dev)) continue;
                foundInserts.push_back(deviceId(dev));
            }
        }
    }
    if (void* rack = rackSynthFolder()) {
        int32_t n = vcall<int32_t>(rack, kVslotChildCount);
        if (n > 256) n = 256;
        for (int32_t i = 0; i < n; ++i) add(vcall<void*>(rack, kVslotChildAt, i));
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
        // an insert entry also lives while a Cubase preset load / a restore of it is still being settled
        bool busy = d.curGroup || (d.insert && (d.swPending || (d.inLoad && now - d.swMs < 10000) || now < d.ignoreUntilMs));
        if (!isFound && !busy) {
            if (d.snap && (!d.insert || d.editorSeen))       // transient loadPreset / restore entries of an insert never had a rolling snapshot to report
                g_H->log(g_H, CU_LOG_INFO, d.insert ? "preset undo: insert dev %llx: editor closed or insert gone, its %zu B snapshot is freed"
                                                    : "preset undo: dev %llx left the active project, its %zu B snapshot is freed",
                         static_cast<unsigned long long>(it->first), d.snap->bytes());
            it = g_devs.erase(it);
        } else {
            ++it;
        }
    }
}

// The state of an instrument right now, for a group's "after" (settled: Cubase just committed the burst).
BlobPtr captureForGroup(Group& g)
{
    void* dev = resolveDeviceByInstanceId(g.devId);
    if (!dev || classifyDevice(dev) == InstKind::None) return nullptr;
    bool big = false;
    return captureState(dev, g.devId, &big);
}

// ======================= 0.4: History entries for plug-in loads =======================
// A load that changes no automatable parameter makes no Cubase History entry. For the plug-ins in loadUndoPlugins this
// builds one: the plug-in announced a change (restartComponent) while its editor is open, stayed quiet for kSettleMs, and the
// state now differs from the snapshot taken before the announcement. The entry is Cubase's own kind of object, built the way
// commitKey 0x2CF2A30 builds them (same allocator, constructors, vtables, ValueStates, the same two commit calls), for one
// automatable parameter with before == after: Cubase's own code frees it (redo-drop, trim), Undo / Redo of it find the
// whole states through g_changes like any other group.

struct CarParamCtx { void* dev; IEditController* ec; uint32_t tag; float value; bool found; char16_t title[129]; };
void pickCarParamImpl(void* p)
{
    auto* c = static_cast<CarParamCtx*>(p);
    int32 n = c->ec->getParameterCount();
    if (n > 20000) n = 20000;
    // The last automatable parameter: the one a user is least likely to edit right after a load. An edit of this parameter that Cubase
    // merges into the entry below the carrier (before the carrier exists) or that is replayed over it would put a stale value back.
    for (int32 i = n - 1; i >= 0; --i) {
        ParameterInfo pi{};
        if (c->ec->getParameterInfo(i, pi) != kResultOk) continue;
        if (!(pi.flags & ParameterInfo::kCanAutomate) || (pi.flags & (ParameterInfo::kIsReadOnly | ParameterInfo::kIsProgramChange | ParameterInfo::kIsBypass))) continue;
        uint32_t tag = pi.id + kVstParamTagBase;
        void* val = vcall<void*>(c->dev, kVslotEffectFindValue, static_cast<int32_t>(tag));
        if (!val || !vcall<uint8_t>(val, kVslotIsAutomatable)) continue;
        c->tag = tag;
        {   size_t k = 0; for (; k < 128 && pi.title[k]; ++k) c->title[k] = static_cast<char16_t>(pi.title[k]); c->title[k] = 0; }
        c->value = vcall<float>(static_cast<char*>(val) + kOffValueIface, kVslotValueGetNorm);
        c->found = true;
        return;
    }
}

struct CarBuild {
    void*    dev = nullptr;
    uint64_t id = 0;
    uint32_t tag = 0;
    float    value = 0.f;
    void*    action = nullptr;      // GDeviceAction, one reference held by the builder
    char*    change = nullptr;      // GDeviceChange, owned by the action
    int      count = 0;
    int      diag = 0;              // 1 no history service, 2 allocation failed, 3 no channel bound, 4 empty action, 99 fault
};

// Stage 1 (plain C++ only: SEH). commitKey 0x2CF3312 .. 0x2CF36DB.
bool sehConstructCarrier(CarBuild* in)
{
    __try {
        const CarrierApi& a = g_car;
        void* host = g_vstHistoryHost();
        void* svc = host ? *reinterpret_cast<void* const*>(static_cast<const char*>(host) + kOffHistHostStateMgr) : nullptr;
        if (!svc) { in->diag = 1; return false; }
        double tNow = 0.0;
        getCubaseClockSec(tNow);
        int64_t timeI = static_cast<int64_t>(tNow);                 // as commitKey: the transport clock, truncated
        uint64_t id = in->id;
        int32_t tag = static_cast<int32_t>(in->tag);
        void* action = a.alloc(kCarActionSize);
        if (!action) { in->diag = 2; return false; }
        a.actionCtor(action);
        in->action = action;
        char* ch = static_cast<char*>(a.alloc(kCarChangeSize));
        if (!ch) { in->diag = 2; return false; }
        a.changeBaseCtor(ch);
        *reinterpret_cast<const void**>(ch + 0x00) = g_car.vtChange0;
        *reinterpret_cast<const void**>(ch + 0x10) = g_car.vtChange10;
        *reinterpret_cast<int32_t*>(ch + kOffChangeType) = 1;
        *reinterpret_cast<float*>(ch + 0x24) = in->value;           // before
        *reinterpret_cast<float*>(ch + 0x28) = in->value;           // after
        *reinterpret_cast<uint64_t*>(ch + kOffChangeInstanceId) = id;
        *reinterpret_cast<uint64_t*>(ch + kOffChangeTag) = static_cast<uint32_t>(tag);
        a.fstringCtor(ch + kOffChangeText);
        *reinterpret_cast<const void**>(ch + kOffChangeText) = g_car.vtFString;
        *reinterpret_cast<uint64_t*>(ch + 0x58) = 0;
        *reinterpret_cast<void**>(ch + kOffChangeAction) = action;
        a.member68(ch + 0x68);
        a.member88(ch + 0x88);
        a.memberA8(ch + 0xA8);
        a.memberC8(ch + 0xC8);
        a.member68(ch + 0xE8);
        a.member108(ch + 0x108);
        a.member108(ch + 0x128);
        *reinterpret_cast<int64_t*>(ch + kOffChangeUndoStateIdx) = -1;   // undo and redo ValueState index
        in->change = ch;
        hkInitFromInstanceId(ch, id);                               // Cubase's binding to the channel (+ our rack fix)
        // An entry that is not bound to a channel (+0xD8) would be invisible in MixConsole History and is not committed: find out before
        // the ValueStates are registered in the service (they could not be taken back).
        if (*reinterpret_cast<void* const*>(ch + kOffChangeChannel) == nullptr) { in->diag = 3; return false; }
        a.formatName(ch);                                           // "<device> / <parameter>"
        for (int k = 0; k < 2; ++k) {                               // the undo and the redo ValueState
            void* out = nullptr;
            vcall<void*>(static_cast<char*>(host) + kOffHistHostIface, kVslotHistMakeValue, &out, &timeI, &id, &tag, static_cast<double>(in->value));
            void* held = out;
            out = nullptr;
            int32_t ix = vcall<int32_t>(svc, kVslotHistAddState, &held);
            if (held) vcall<uint32_t>(held, kVslotRelease);
            *reinterpret_cast<int32_t*>(ch + (k == 0 ? kOffChangeUndoStateIdx : kOffChangeRedoStateIdx)) = ix;
        }
        a.append(action, ch + 0x10, 0);
        in->count = vcall<int32_t>(static_cast<char*>(action) + kOffActionChanges, 2);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { in->diag = 99; return false; }
}

// Stage 3: the title, then the same two commit calls as commitKey 0x2CF3849 / 0x2CF3852. An entry that is not bound to a
// channel (+0xD8) would be invisible in MixConsole History: it is not committed.
bool sehFinishCarrier(CarBuild* in, const char16_t* title)
{
    __try {
        if (title) g_car.setTitle(in->action, title);
        if (*reinterpret_cast<void* const*>(in->change + kOffChangeChannel) == nullptr) { in->diag = 3; return false; }
        if (in->count <= 0) { in->diag = 4; return false; }
        g_car.commitStep(in->action);
        g_car.pushToUndo(in->action);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { in->diag = 99; return false; }
}

bool sehReleaseAction(void* action)
{
    __try { vcall<uint32_t>(action, kVslotRelease); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// "<plug-in> / <what>": the plug-in part is what Cubase's formatName wrote ("<device name> / <parameter>"), the rest ours.
std::u16string carrierTitle(void* action, const std::wstring& anchor = std::wstring())
{
    std::wstring cur;
    readFString(static_cast<const char*>(action) + kOffActionTitle, cur);
    // With the known parameter name (our own anchor) cut exactly that suffix; else at the first " / " (a device name with " / " in it is
    // far rarer than a parameter name with one: Cubase's own entries name the first changed parameter).
    std::wstring suffix = L" / " + anchor;
    size_t pos = std::wstring::npos;
    if (!anchor.empty() && cur.size() >= suffix.size() && cur.compare(cur.size() - suffix.size(), suffix.size(), suffix) == 0) pos = cur.size() - suffix.size();
    else pos = cur.find(L" / ");
    std::wstring prefix = (pos == std::wstring::npos) ? cur : cur.substr(0, pos);
    bool zh = CU_HOST_HAS_FN(g_H, uiLanguage) && g_H->uiLanguage() && std::strcmp(g_H->uiLanguage(), "zh") == 0;
    std::u16string t(prefix.begin(), prefix.end());
    if (!t.empty()) t += u" / ";
    t += zh ? u"\u97f3\u8272\u53d8\u66f4" : u"Sound change";
    return t;
}

bool sehSetActionTitle(void* action, const char16_t* title)
{
    __try { g_car.setTitle(action, title); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Cubase's own entry for the load of a loadUndoPlugins plug-in gets the same title as a carrier entry ("Kontakt 8 / Sound change"
// instead of "Kontakt 8 / <first changed parameter>"), set right after formatName named it, so the History window never shows the other.
void retitleChange(void* change)
{
    void* action = *reinterpret_cast<void* const*>(static_cast<const char*>(change) + kOffChangeAction);
    if (!action || !readableMem(action, kOffActionTitle + 0x18) || !isTypeOf(action, "GDeviceAction")) return;
    std::u16string t = carrierTitle(action);
    sehSetActionTitle(action, t.c_str());
}

// Builds the entry for `dev`; returns its GDeviceChange (owned by Cubase's History now) or nullptr (logged).
uint32_t g_lastCarrierTag = 0;     // the anchor parameter of the last carrier (log only)

void* buildCarrierEntry(void* dev, uint64_t id, std::string* titleOut)
{
    IComponent* comp = nullptr; IEditController* ec = nullptr;
    if (!plugInterfaces(dev, comp, ec)) return nullptr;
    CarParamCtx pc{ dev, ec, 0, 0.f, false, {} };
    if (!sehRun(pickCarParamImpl, &pc) || !pc.found) {
        g_H->log(g_H, CU_LOG_WARN, "preset undo: no automatable parameter to hang a History entry on for dev %llx", static_cast<unsigned long long>(id));
        return nullptr;
    }
    CarBuild cb;
    cb.dev = dev; cb.id = id; cb.tag = pc.tag; cb.value = pc.value;
    g_lastCarrierTag = pc.tag;
    if (!sehConstructCarrier(&cb)) {
        if (cb.diag == 99 || cb.diag == 3) {
            g_carrierOk = false;     // objects may be half built (3: a change that is bound to no channel is left behind): nothing is freed, and no second try
            clearCarrierCandidates();
            g_H->log(g_H, CU_LOG_ERROR, cb.diag == 99 ? "preset undo: building a History entry faulted; History entries for plug-in loads are off for this session"
                                                      : "preset undo: a History entry could not be bound to a channel; History entries for plug-in loads are off for this session");
            if (cb.diag == 3 && cb.action) sehReleaseAction(cb.action);
        } else {
            g_H->log(g_H, CU_LOG_WARN, "preset undo: History entry for dev %llx not built (stage 1, code %d)", static_cast<unsigned long long>(id), cb.diag);
            if (cb.action) sehReleaseAction(cb.action);
        }
        return nullptr;
    }
    std::wstring anchor(reinterpret_cast<const wchar_t*>(pc.title));
    std::u16string title = carrierTitle(cb.action, anchor);
    bool ok = sehFinishCarrier(&cb, title.c_str());
    if (cb.diag == 99) {
        g_carrierOk = false;
        clearCarrierCandidates();
        g_H->log(g_H, CU_LOG_ERROR, "preset undo: committing a History entry faulted; History entries for plug-in loads are off for this session");
        return nullptr;
    }
    sehReleaseAction(cb.action);     // ours: Cubase's History holds its own reference now (or this frees an unused action)
    if (!ok) {
        g_H->log(g_H, CU_LOG_WARN, "preset undo: History entry for dev %llx not committed (code %d)", static_cast<unsigned long long>(id), cb.diag);
        return nullptr;
    }
    if (titleOut) {
        int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(title.c_str()), static_cast<int>(title.size()), nullptr, 0, nullptr, nullptr);
        titleOut->assign(n > 0 ? n : 0, '\0');
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(title.c_str()), static_cast<int>(title.size()), titleOut->data(), n, nullptr, nullptr);
    }
    return cb.change;
}

// restartComponent(values / titles) of a plug-in in the loadUndoPlugins list: a load may have happened. The first signal of a
// burst fixes its before-state (a snapshot that was fresh at that moment); later signals only extend the burst.
// Not while we apply a state ourselves, not in the plug-in's echo window, not with its editor closed (project load,
// automation, MIDI, a plug-in busy in the background: only a load made in the plug-in's own window gets an entry).
void onCarrierTrigger(void* dev, uint64_t id, const std::string& cls, int32_t flags)
{
    if (!g_carrierOk || g_applying || !g_carrierEnabled.load() || !classGetsCarrier(lowerTrim(cls))) return;
    uint64_t now = GetTickCount64();
    if (!editorOpen(dev)) {
        static auto& s_logged = *new std::unordered_set<uint64_t>;   // UI thread only, never destroyed
        if (s_logged.size() < 256 && s_logged.insert(id).second)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change while its plug-in window is closed: not treated as a load", static_cast<unsigned long long>(id));
        return;
    }
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(id);
    if (it == g_devs.end()) return;
    DevInfo& d = it->second;
    if (now < d.ignoreUntilMs || now < d.carIgnoreUntilMs) {
        if (now < d.carIgnoreUntilMs && d.applyMs)       // restart events of the restore keep coming: the window stays open (bounded)
            d.carIgnoreUntilMs = std::min(std::max(d.carIgnoreUntilMs, now + kEchoSlideMs), std::max(d.carIgnoreUntilMs, d.applyMs + kEchoMaxMs));
        return;
    }
    d.carRead.reset();                                   // the plug-in announced again: what was looked at is no longer settled
    if (!d.carMs) {
        d.carBefore = d.preBurst ? d.preBurst : ((d.snap && !d.dirty) ? d.snap : BlobPtr());
        d.carFirstMs = now;
        g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a possible load (restartComponent 0x%x), before-state %s; its state is read after %llu ms of quiet",
                 static_cast<unsigned long long>(id), static_cast<unsigned>(flags), d.carBefore ? "kept" : "NOT available", static_cast<unsigned long long>(kSettleMs));
    }
    d.carMs = now;
}

// The plug-in has been quiet for kSettleMs: read its state; a real change makes the entry.
void carrierFinish(uint64_t id, char* pd)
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
        d.carMs = 0;                                    // re-armed below when the state is still moving
        if (!before && !d.carNoBeforeLogged) { d.carNoBeforeLogged = true; logNoBefore = true; }
    }
    void* dev = resolveDeviceByInstanceId(id);
    InstKind kind = dev ? classifyDevice(dev) : InstKind::None;
    if (kind == InstKind::None || !g_carrierEnabled.load() || !wholeStateAllowed(dev, kind == InstKind::Insert)) return;
    if (isUnboundRackDevice(id)) {      // an F11 rack instrument without an active output channel has no channel to hang an entry on (no entry either in stock Cubase)
        static auto& s_unbound = *new std::unordered_set<uint64_t>;   // UI thread only, never destroyed
        if (s_unbound.size() < 256 && s_unbound.insert(id).second)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx is a rack instrument without an active output: its loads get no History entry", static_cast<unsigned long long>(id));
        return;
    }
    if (!before) {
        if (logNoBefore)
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change but has no fresh before-state (state over the cap, or not read yet): that load is not undoable",
                     static_cast<unsigned long long>(id));
        return;
    }
    bool big = false;
    BlobPtr after = captureState(dev, id, &big);
    if (!after) return;                                  // captureState logged why
    long long sb = static_cast<long long>(before->comp.size() + before->ctrl.size());
    long long sa = static_cast<long long>(after->comp.size() + after->ctrl.size());
    long long delta = sa - sb;
    {
        std::lock_guard<std::mutex> lk(g_mx);            // the state read now is the new snapshot either way
        auto it = g_devs.find(id);
        if (it != g_devs.end()) { it->second.snap = after; it->second.dirty = false; it->second.failed = false; it->second.preBurst.reset(); }
    }
    if (delta > -static_cast<long long>(kCarrierMinDeltaBytes) && delta < static_cast<long long>(kCarrierMinDeltaBytes)) {
        g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx announced a change, its state moved by %lld B only (under %zu): no History entry",
                 static_cast<unsigned long long>(id), delta, kCarrierMinDeltaBytes);
        return;
    }
    // Two looks, one quiet time apart, must agree: a slow load (a lone announcement, then the instrument arrives after more than
    // kSettleMs) would otherwise get a carrier entry for its first half and a Cubase entry for the second.
    uint64_t now = GetTickCount64();
    long long sf = firstLook ? static_cast<long long>(firstLook->comp.size() + firstLook->ctrl.size()) : 0;
    if (!firstLook || sa - sf >= static_cast<long long>(kCarrierMinDeltaBytes) || sf - sa >= static_cast<long long>(kCarrierMinDeltaBytes)) {
        if (firstLook && now - firstMs > kCarrierMaxWaitMs) {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx state kept changing for %llu ms: no History entry, ignored for %llu s",
                     static_cast<unsigned long long>(id), static_cast<unsigned long long>(kCarrierMaxWaitMs), static_cast<unsigned long long>(kCarrierMuteMs / 1000));
            std::lock_guard<std::mutex> lk(g_mx);
            auto it = g_devs.find(id);
            if (it != g_devs.end()) it->second.carIgnoreUntilMs = now + kCarrierMuteMs;
            return;
        }
        g_H->log(g_H, firstLook ? CU_LOG_INFO : CU_LOG_DEBUG,
                 firstLook ? "preset undo: dev %llx state still moving (%lld B, then %lld B): looking again after %llu ms of quiet"
                           : "preset undo: dev %llx first look at the state: %lld B (before the announcement %lld B): a second look follows after %llu ms of quiet",
                 static_cast<unsigned long long>(id), firstLook ? sf : sa, firstLook ? sa : sb, static_cast<unsigned long long>(kSettleMs));
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(id);
        if (it != g_devs.end() && !it->second.carMs) {   // (a new announcement while we read would have started its own candidate)
            it->second.carBefore = before;
            it->second.carRead = after;
            it->second.carFirstMs = firstMs ? firstMs : now;
            it->second.carMs = now;
        }
        return;
    }
    std::string title;
    void* change = buildCarrierEntry(dev, id, &title);
    if (!change) return;
    if (pd) {   // the entry sits on top of the History now: Cubase must not merge the user's next edit of its parameter into an entry below it
        *reinterpret_cast<double*>(pd + kOffProjLastCommitSec) = -1.0e12;
    }
    auto g = std::make_shared<Group>();
    g->devId = id;
    g->before = before;
    g->after = after;
    g->announced = true;
    g->retitle = true;
    g->leader = change;
    g->members = 1;
    g->leaderRedoIdx = *reinterpret_cast<const int32_t*>(static_cast<char*>(change) + kOffChangeRedoStateIdx);
    size_t held;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_groups.push_back(g);
        g_changes[change] = g;
        auto it = g_devs.find(id);
        if (it != g_devs.end()) it->second.latest = g;
        held = g_liveBytes.load();
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: History entry \"%s\" for dev %llx carries its whole state (before %lld B, after %lld B, read in %.1f ms); anchored on parameter tag 0x%x; states held now %zu B",
             title.c_str(), static_cast<unsigned long long>(id), sb, sa, after->readMs, g_lastCarrierTag, held);
}

// Called at the end of a pass that found History idle (UI thread): finishes the load candidates whose plug-in is quiet, one per pass
// (a read can take a few hundred ms for a big state), and drops those that never settle.
void resolveCarriers(uint64_t now, char* pd)
{
    uint64_t ready = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!d.carMs) continue;
            bool announcing = now - d.carMs < kSettleMs;
            if (announcing && now - d.carFirstMs > kCarrierMaxWaitMs) {      // restarts without end: not a load
                d.carMs = 0; d.carBefore.reset(); d.carRead.reset(); d.carIgnoreUntilMs = now + kCarrierMuteMs;
                g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx kept announcing for %llu ms: not treated as a load, ignored for %llu s",
                         static_cast<unsigned long long>(kv.first), static_cast<unsigned long long>(kCarrierMaxWaitMs), static_cast<unsigned long long>(kCarrierMuteMs / 1000));
                continue;
            }
            if (now - d.carMs > 30000) { d.carMs = 0; d.carBefore.reset(); d.carRead.reset(); continue; }
            if (!announcing && !ready) ready = kv.first;
        }
    }
    if (ready) carrierFinish(ready, pd);
}

// ======================= 0.3.1: states of devices that are gone =======================
// Cubase never frees its History entries at project close, nor when another project is loaded in the same process (they go only
// when the Redo stack is dropped): the GDeviceChange objects of a closed project stay allocated for the rest of the session, and so did
// the plug-in states this mod keeps for them (Kontakt: up to 8 MB each). The states are the mod's own, so the mod frees them: an
// entry whose device no longer resolves (its channel was destroyed with the project, or the instrument was removed or replaced) can
// never be restored to a state anyway, because applyState needs the very plug-in instance the state was read from. It loses its
// group and states (Undo / Redo of it are Cubase's value replay, as in 0.1) and so does the rolling snapshot of the device.
// UI thread only: resolving a device walks Cubase objects.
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
        if (id && !resolveDeviceByInstanceId(id)) gone.push_back(id);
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
                (*it)->before.reset(); (*it)->after.reset(); (*it)->leader = nullptr;
                it = g_groups.erase(it);
                ++groups;
            } else ++it;
        }
        for (auto it = g_devs.begin(); it != g_devs.end();) {
            if (isGone(it->first)) { if (it->second.snap) ++snaps; it = g_devs.erase(it); } else ++it;
        }
        for (uint64_t id : gone) g_overCapIns.erase(id);
        after = g_liveBytes.load();
        left = g_groups.size();
    }
    g_H->log(g_H, CU_LOG_INFO, "preset undo: %s: %zu device(s) gone, %zu History entr%s and %zu snapshot(s) released; plug-in states held %zu B -> %zu B (%zu entries left)",
             why, gone.size(), groups, groups == 1 ? "y" : "ies", snaps, before, after, left);
}

void onHostEvent(void*, CuEvent ev)
{
    if (ev == CU_EVENT_PROJECT_CHANGED && g_active.load(std::memory_order_acquire)) sweepGoneDevices("project changed");
}

// After Cubase's commit ran (UI thread, end of every commitIdle): finish the groups of this commit (read their
// after state), close finished switch bursts, forget switch triggers that never became an entry, and refresh
// one stale snapshot when History is idle.
void postCommit(void* tracker)
{
    if (!onUiThread()) return;
    uint64_t now = GetTickCount64();
    refreshSettings(now, 5000);
    bool enabled = g_enabled.load();

    auto* pd = static_cast<char*>(g_getProjectData ? g_getProjectData(tracker) : nullptr);
    auto historyIdle = [pd]() {
        return pd &&
            *reinterpret_cast<void* const*>(pd + kOffProjPendingStruct) == nullptr &&
            *reinterpret_cast<const uint64_t*>(pd + kOffProjPendingSize) == 0 &&
            *reinterpret_cast<const uint64_t*>(pd + kOffProjStagedSize) == 0;
    };
    bool idle = historyIdle();

    // 1. Groups opened by this commit: read the after state now; it is also the new snapshot.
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
            if (it != g_devs.end()) { g = it->second.curGroup; it->second.curGroup.reset();
                                      it->second.swPending = false; it->second.swBefore.reset(); }
        }
        if (!g) continue;
        bool keep;
        int members;
        BlobPtr afterEarly;       // read ahead for a group that is kept only because a load candidate was waiting
        {
            std::lock_guard<std::mutex> lk(g_mx);
            members = g->members;
            keep = g->announced || members >= g_minBurst.load();
        }
        if (!keep && g->carBurst && g_carrierOk) {
            // Committed while a load candidate waited: this commit is the load's own entry (Kontakt: a load that syncs one parameter, more
            // than kBurstStartMs after the restart, or a knob edited while the unload waited) when the state moved the way a load moves it
            // (the size rule of carrierFinish); else it is a plain knob, and the candidate goes on.
            afterEarly = captureForGroup(*g);
            if (afterEarly && g->before) {
                long long dl = static_cast<long long>(afterEarly->comp.size() + afterEarly->ctrl.size()) -
                               static_cast<long long>(g->before->comp.size() + g->before->ctrl.size());
                keep = dl >= static_cast<long long>(kCarrierMinDeltaBytes) || dl <= -static_cast<long long>(kCarrierMinDeltaBytes);
            }
        }
        {
            std::lock_guard<std::mutex> lk(g_mx);
            if (!keep) {
                // an ordinary edit (a knob): stock value replay, no stored state, no getState; its snapshot is refreshed
                size_t gone = g->leader ? g_changes.erase(g->leader) : 0;
                if (gone < static_cast<size_t>(members))        // the leader died mid-commit, or the minimum is above 2: find the others
                    for (auto it = g_changes.begin(); it != g_changes.end();) it = (it->second == g) ? g_changes.erase(it) : std::next(it);
                g_groups.erase(std::remove(g_groups.begin(), g_groups.end(), g), g_groups.end());
                g->before.reset();
                auto di = g_devs.find(id);
                if (di != g_devs.end()) { di->second.dirty = true; di->second.preBurst.reset(); }   // lastEventMs stays the last edit: the refresh is not delayed
            }
        }
        if (!keep) continue;
        if (g->carBurst && g_carrierOk) {   // Cubase's own entry for the load of a carrier plug-in: titled like a carrier entry, and the candidate is served
            if (g->leader) retitleChange(g->leader);
            std::lock_guard<std::mutex> lk(g_mx);
            g->retitle = true;
            auto di = g_devs.find(id);
            if (di != g_devs.end()) { di->second.carMs = 0; di->second.carBefore.reset(); di->second.carRead.reset(); }
        }
        BlobPtr after = afterEarly ? afterEarly : captureForGroup(*g);
        std::lock_guard<std::mutex> lk(g_mx);
        auto dev0 = g_devs.find(id);
        if (dev0 != g_devs.end()) dev0->second.preBurst.reset();
        if (after) {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: History entry of dev %llx carries its whole state (before %zu B, after %zu B read in %.1f ms, %d changes, %s)",
                     static_cast<unsigned long long>(id), g->before ? g->before->bytes() : size_t(0), after->bytes(), after->readMs, members,
                     g->announced ? "announced by the plug-in or a Cubase preset load" : (g->carBurst && members < g_minBurst.load() ? "committed while a load was waited for" : "burst of edits, not announced"));
            g->after = after;
            if (g->leader) g->leaderRedoIdx = *reinterpret_cast<const int32_t*>(static_cast<char*>(g->leader) + kOffChangeRedoStateIdx);
            auto it = g_devs.find(id);
            if (it != g_devs.end()) { it->second.snap = after; it->second.dirty = false; it->second.failed = false; }
        } else {
            g_H->log(g_H, CU_LOG_INFO, "preset undo: no after state for dev %llx, that entry keeps Cubase's parameter Undo",
                     static_cast<unsigned long long>(id));
            g->before.reset();
        }
    }

    // 2. Pending switches: expire, or close a burst whose edits were committed (merged into the previous
    //    entry, or without a new change).
    if (g_anyPending) {
        bool any = false;
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!d.swPending) continue;
            if (now - d.swMs > kSwitchExpiryMs) { d.swPending = false; d.swBefore.reset(); continue; }
            if (d.swStarted && idle) { d.swPending = false; d.swBefore.reset(); continue; }
            any = true;
        }
        g_anyPending = any;
    }

    // 3. Merge check for EVERY group on every commit pass (it does not depend on a restartComponent): when
    //    Cubase merged a later burst into an entry it rewrote the redo value-state index of the entry's
    //    changes; the entry's "after" state is then read again.
    if (idle) {
        std::vector<GroupPtr> merged;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            for (auto& g : g_groups) {
                if (!g->after || !g->leader || g->undone) continue;
                int cur = *reinterpret_cast<const int32_t*>(static_cast<char*>(g->leader) + kOffChangeRedoStateIdx);
                if (cur != -1 && cur != g->leaderRedoIdx) merged.push_back(g);
            }
        }
        for (auto& g : merged) {
            BlobPtr after = captureForGroup(*g);
            std::lock_guard<std::mutex> lk(g_mx);
            if (!g->leader || g->undone) continue;
            g->leaderRedoIdx = *reinterpret_cast<const int32_t*>(static_cast<char*>(g->leader) + kOffChangeRedoStateIdx);
            if (after) {
                g->after = after;
                auto it = g_devs.find(g->devId);
                if (it != g_devs.end()) { it->second.snap = after; it->second.dirty = false; it->second.failed = false; }
                g_H->log(g_H, CU_LOG_INFO, "preset undo: a later burst was merged into the entry of dev %llx, after state read again",
                         static_cast<unsigned long long>(g->devId));
            } else {
                g->after.reset();   // cannot be read: that entry keeps Cubase's parameter replay for Redo
                g->before.reset();
            }
        }
    }

    // 4. Nothing pending or staged in Cubase's History: no burst of edits is in progress, so no device may keep the
    //    before-state of one (the groups of this commit have taken theirs; a merged or dropped burst leaves none behind).
    //    Re-read: steps 1 and 3 call the plug-in's getState, which may emit edits synchronously.
    idle = historyIdle();
    if (idle) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) kv.second.preBurst.reset();
    }

    if (now - g_lastPumpMs < 100) return;
    g_lastPumpMs = now;
    if (now - g_lastSweepMs >= kSweepEveryMs) { g_lastSweepMs = now; sweepGoneDevices("periodic"); }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs)
            if (!kv.second.restored.empty() && now >= kv.second.ignoreUntilMs) kv.second.restored.clear();
    }
    if (!idle) return;      // an edit is waiting for Cubase to commit it: states are not settled

    if (!enabled) {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) { kv.second.snap.reset(); kv.second.preBurst.reset(); kv.second.dirty = true; kv.second.carMs = 0; kv.second.carBefore.reset(); kv.second.carRead.reset(); }
        return;
    }

    if (g_carrierOk) resolveCarriers(now, pd);

    bool withInserts = g_insertsEnabled.load() && g_insertsOk;
    if (now - g_lastScanMs >= (withInserts ? kScanInsertsEveryMs : kScanEveryMs)) {
        g_lastScanMs = now;
        scanDevices(withInserts);
    }

    uint64_t pick = 0;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        for (auto& kv : g_devs) {
            DevInfo& d = kv.second;
            if (!d.dirty && d.snap) continue;
            if (d.carMs) continue;                      // a load candidate waits: its read comes first
            if (d.failed) continue;                     // not retried until the instrument is edited again
            if (d.lastEventMs != 0 && now - d.lastEventMs < kSettleMs) continue;
            if (now < d.retryAtMs) continue;
            pick = kv.first;
            break;
        }
    }
    if (!pick) return;
    void* dev = resolveDeviceByInstanceId(pick);
    InstKind pickKind = dev ? classifyDevice(dev) : InstKind::None;
    if (pickKind == InstKind::None) {
        std::lock_guard<std::mutex> lk(g_mx);
        g_devs.erase(pick);
        return;
    }
    if (pickKind == InstKind::Insert && (!g_insertsEnabled.load() || !editorOpen(dev))) {
        // editor closed (or the insert part switched off): no rolling snapshot; kept only while a switch / restore settles
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(pick);
        if (it != g_devs.end()) { it->second.snap.reset(); it->second.preBurst.reset(); it->second.dirty = true; it->second.retryAtMs = now + kScanInsertsEveryMs; }
        return;
    }
    std::string cls = deviceClassId(dev);
    bool optedOut = classOptedOut(lowerTrim(cls));
    bool first = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_devs.find(pick);
        if (it == g_devs.end()) return;
        it->second.cls = cls;
        if (!it->second.seen) { it->second.seen = true; first = true; }
        if (first && pickKind == InstKind::Insert) {        // an insert entry comes and goes with its editor: log its class id once
            if (g_seenInserts.size() > 4096) g_seenInserts.clear();
            first = g_seenInserts.insert(pick).second;
        }
        if (optedOut) { it->second.snap.reset(); it->second.failed = true; it->second.dirty = false; }
    }
    if (first)
        g_H->log(g_H, CU_LOG_INFO, "preset undo: %s dev %llx, plug-in class id %s%s", pickKind == InstKind::Insert ? "insert" : "instrument",
                 static_cast<unsigned long long>(pick), cls.c_str(), optedOut ? " (opted out in the settings)" : "");
    if (optedOut) return;
    bool big = false;
    BlobPtr b = captureState(dev, pick, &big);
    std::lock_guard<std::mutex> lk(g_mx);
    auto it = g_devs.find(pick);
    if (it == g_devs.end()) return;
    DevInfo& d = it->second;
    d.preBurst.reset();                 // whatever burst it belonged to is over
    if (b) {
        d.snap = b;
        d.dirty = false;
        d.failed = false;
    } else {
        // keep the last good snapshot (it stays marked stale, so no switch uses it as a before-state);
        // an over-cap / non-fitting instrument has no usable snapshot at all
        d.failed = true;
        d.retryAtMs = now + (big ? kCaptureBigBackoffMs : kCaptureFailBackoffMs);
        if (big) d.snap.reset();
    }
}

// Detour 1: MixerHistory::shouldTrack(PDeviceNode* dev, Binding::Value* val)
uint8_t __fastcall hkShouldTrack(void* dev, void* val)
{
    // Always invoke original first so any downstream hook chained behind vst-history sees every call (W2).
    uint8_t orig = g_origShouldTrack(dev, val);
    if (!g_active.load(std::memory_order_acquire))
        return orig;

    // Suppress value notifications strictly on the exact ASynthSlot* currently inside ASynthSlot::setFx
    // on this thread (W2 + H4). Intentionally overrides both stock-positive decisions (e.g. outgoing
    // tag 0x1002/0x100b teardown notifications) and any downstream hook's positive return for that
    // specific slot only (W-b), preventing default-preset init bursts and outgoing teardown edits
    // without affecting any other synth slot (e.g. during modal dialogs) or insert effects.
    if (g_setFxDepth > 0 && dev && val && isTypeOf(dev, "VstCtrlEffect")) {
        void* parent = vcall<void*>(dev, kVslotGetParent);
        if (isSlotInSetFx(parent))
            return 0;
    }

    if (orig) {
        // 0.3: stock already records insert edits. A table entry exists only for an insert with its editor open (or around a
        // preset load / restore): note the edit (before-state, settle time) and drop echoes of our own restore, exactly as
        // for instruments. Everything else keeps Cubase's answer.
        if (dev && val && onUiThread() && g_enabled.load(std::memory_order_relaxed) && g_insertsEnabled.load(std::memory_order_relaxed) &&
            *reinterpret_cast<const uint32_t*>(static_cast<const char*>(val) + kOffValueTag) >= kVstParamTagBase && isTypeOf(dev, "VstCtrlInternalEffect")) {
            bool known;
            {
                std::lock_guard<std::mutex> lk(g_mx);
                auto it = g_devs.find(deviceId(dev));
                known = it != g_devs.end() && it->second.insert;
            }
            if (known && classifyInsert(dev) == InstKind::Insert)
                return noteInstrumentEdit(dev, val) ? orig : 0;
        }
        return orig;
    }

    // Never alter structural ChangeFollower scopes (val == nullptr).
    if (!dev || !val)
        return 0;

    if (!isTypeOf(dev, "VstCtrlEffect"))
        return 0;

    // Match insert-effect parameter rules: automatable VST parameter (tag >= 0x1069).
    if (!vcall<uint8_t>(val, kVslotIsAutomatable))
        return 0;
    uint32_t tag = *reinterpret_cast<const uint32_t*>(static_cast<const char*>(val) + kOffValueTag);
    if (tag < kVstParamTagBase)
        return 0;

    void* parent = vcall<void*>(dev, kVslotGetParent);
    if (!parent || !isTypeOf(parent, "ASynthSlot"))
        return 0;

    void* gp = vcall<void*>(parent, kVslotGetParent);
    if (!gp)
        return 0;

    // Track instrument (Instrument / Drum / Sampler track; all inherit VstInstrumentChannel).
    // Keep Cubase's own project-mixer rule: channel must live under active "VST Mixer\Channels" (W1).
    if (isTypeOf(gp, "VstInstrumentChannel")) {
        void* channelsNode = activeMixerChannelsNode();
        if (channelsNode && isUnderNode(gp, channelsNode))
            return noteInstrumentEdit(dev, val) ? 1 : 0;   // false: echo of our own restore (0.2)
        return 0;
    }

    // F11 VST Instruments rack: only accept when at least one active output channel exists.
    void* rackFolder = rackSynthFolder();
    if (rackFolder && gp == rackFolder && findActiveRackOutputChannel(parent) != nullptr)
        return noteInstrumentEdit(dev, val) ? 1 : 0;

    return 0;
}

// Detour 2: MixerHistory::GDeviceChange::initFromInstanceId(GDeviceChange*, uint64_t instanceId)
void __fastcall initFromInstanceIdFixups(void* change, uint64_t instanceId)
{
    g_origInitFromInstId(change, instanceId);
    if (!g_active.load(std::memory_order_acquire) || !change || instanceId == 0)
        return;

    auto* base = static_cast<char*>(change);

    // Only touch value changes (type == 1).
    if (*reinterpret_cast<const int32_t*>(base + kOffChangeType) != 1)
        return;

    void* chanPtr = *reinterpret_cast<void* const*>(base + kOffChangeChannel);

    // Case A (applies to all restored value changes, including insert effects and rack instruments):
    // channel restored with saved RuntimeID via MixerChannelListener::slot 2 (0x2CF83C0).
    // orig overwrote change->instanceId (+0x30) with chanId; restore the original device id from
    // Cubase's own ValueState (+0x148) so coalescing and formatName keep targeting the device (W3).
    if (chanPtr != nullptr) {
        int32_t undoStateIdx = *reinterpret_cast<const int32_t*>(base + kOffChangeUndoStateIdx);
        if (undoStateIdx >= 0) {
            uint64_t origDevId = lookupValueStateInstanceId(undoStateIdx);
            if (origDevId != 0 && origDevId != instanceId)
                *reinterpret_cast<uint64_t*>(base + kOffChangeInstanceId) = origDevId;
        }
        return;
    }

    // Case B: initial creation of an F11 rack instrument change whose PMixerChannel (+0xD8) stayed null.
    void* dev = resolveDeviceByInstanceId(instanceId);
    if (!dev || !isTypeOf(dev, "VstCtrlEffect"))
        return;

    void* parent = vcall<void*>(dev, kVslotGetParent);
    if (!parent || !isTypeOf(parent, "ASynthSlot"))
        return;

    void* gp = vcall<void*>(parent, kVslotGetParent);
    void* rackFolder = rackSynthFolder();
    if (!gp || !rackFolder || gp != rackFolder)
        return;

    void* chan = findActiveRackOutputChannel(parent);
    if (!chan)
        return;

    uint64_t chanId = vcall<uint64_t>(static_cast<char*>(chan) + kOffDeviceIInstance, kVslotIInstanceGetId);
    if (chanId == 0)
        return;

    // Let Cubase populate InstanceWeakPtr<PMixerChannel> (+0xC8/+0xD8), construct and
    // attach MixerChannelListener (+0x58) on chan+0x50, and call GDeviceAction::onInitialize,
    // then restore change->instanceId (+0x30) to the instrument effect for naming & coalescing.
    g_origInitFromInstId(change, chanId);
    *reinterpret_cast<uint64_t*>(base + kOffChangeInstanceId) = instanceId;
}

// 0.2: after the fixups above, a change of a device whose preset switch was announced joins a whole-state group.
void __fastcall hkInitFromInstanceId(void* change, uint64_t instanceId)
{
    initFromInstanceIdFixups(change, instanceId);
    if (g_active.load(std::memory_order_acquire) && change && instanceId != 0)
        attachToSwitch(change);
}

// Detour 3: ASynthSlot::setFx(ASynthSlot*, const SetFxParams*)
// TrackedCallListener::onEnterCallScope (0x2CF73F0) pushes 0 (unsuppressed) and returns early
// for ASynthSlot::SetFxScope without creating projData+0x28 (pendingStructuralAction), keeping
// stack depth at 1 so nested APluginSlot::SetFxCall (0x2CF7220) also skips projData+0x28.
uintptr_t __fastcall hkSynthSetFx(void* synthSlot, void* params)
{
    if (!g_active.load(std::memory_order_acquire))
        return g_origSynthSetFx(synthSlot, params);
    return callSynthSetFxGuarded(synthSlot, params);
}

// Detour 4: MixerHistory::TrackedCallListener::commitIdle(TrackedCallListener*)
// Cleans both pending (projData+0x00) and staged (projData+0x70/+0x50/+0x60) sets across all
// mixer devices after Cubase's 0.3s quiet period:
//   - Unbound F11 rack synth keys are pruned immediately so commitKey never produces invisible
//     ghost changes or ghost actions (H2 + C1).
//   - Dead keys (resolveValueKey == nullptr) are pruned immediately on demand whenever another
//     live key is ready to commit (H1 + C1), and otherwise kept for a 2.0s grace window so short
//     Project Undo restores still commit as stock Cubase does (W-a).
void __fastcall hkCommitIdle(void* tracker)
{
    // 0.2: this is the UI thread; everything Cubase creates below (commitKey, GDeviceChange::initFromInstanceId)
    // is a fresh History entry, unlike re-binding of existing changes.
    if (g_uiThread.load(std::memory_order_acquire) == 0)
        g_uiThread.store(GetCurrentThreadId(), std::memory_order_release);
    g_inCommit = onUiThread();
    if (g_active.load(std::memory_order_acquire) && tracker && g_getProjectData &&
        g_resolveValueKey && g_erasePendingKey && g_eraseStagedRange) {
        auto* pd = static_cast<char*>(g_getProjectData(tracker));
        if (pd && *reinterpret_cast<void* const*>(pd + kOffProjPendingStruct) == nullptr) {
            uint64_t pendingSz = *reinterpret_cast<const uint64_t*>(pd + kOffProjPendingSize);
            uint64_t stagedSz  = *reinterpret_cast<const uint64_t*>(pd + kOffProjStagedSize);

            if (pendingSz == 0 && stagedSz == 0) {
                if (!g_deadStamps.empty())
                    clearDeadStampsForProject(pd);
            } else {
                // Match 0x2CF96E0 line 26: do not touch pending/staged before Cubase's 0.3s quiet period.
                double nowSec = 0.0;
                double lastChange = *reinterpret_cast<const double*>(pd + kOffProjLastChangeSec);
                double quietThresh = *reinterpret_cast<const double*>(static_cast<const char*>(tracker) + kOffTrackerQuietSec);
                if (getCubaseClockSec(nowSec) && (nowSec - lastChange > quietThresh)) {
                    std::vector<ValueKey> pendingKeys;
                    std::vector<ValueKey> stagedKeys;
                    if (pendingSz > 0) {
                        pendingKeys.reserve(static_cast<size_t>(pendingSz < 64 ? pendingSz : 64));
                        collectTreeKeys(*reinterpret_cast<void* const*>(pd + kOffProjPendingHead), pendingSz, pendingKeys);
                    }
                    if (stagedSz > 0) {
                        stagedKeys.reserve(static_cast<size_t>(stagedSz < 64 ? stagedSz : 64));
                        collectTreeKeys(*reinterpret_cast<void* const*>(pd + kOffProjStagedHead), stagedSz, stagedKeys);
                    }

                    std::vector<ValueKey> deadPending;
                    std::vector<ValueKey> unboundPending;
                    std::vector<ValueKey> deadStaged;
                    std::vector<ValueKey> unboundStaged;
                    std::vector<ValueKey> liveStaged;
                    bool   hasLivePendingReady = false;
                    size_t editingCount        = 0;

                    for (const auto& k : pendingKeys) {
                        void* val = g_resolveValueKey(&k);
                        if (!val) {
                            deadPending.push_back(k);
                        } else if (vcall<uint8_t>(val, kVslotIsEditing) != 0) {
                            ++editingCount; // Live held edit (D-a): leave untouched.
                        } else if (isUnboundRackDevice(k.instanceId)) {
                            unboundPending.push_back(k);
                        } else {
                            hasLivePendingReady = true;
                        }
                    }

                    for (const auto& k : stagedKeys) {
                        void* val = g_resolveValueKey(&k);
                        if (!val) {
                            deadStaged.push_back(k);
                        } else if (isUnboundRackDevice(k.instanceId)) {
                            unboundStaged.push_back(k);
                        } else {
                            liveStaged.push_back(k);
                        }
                    }

                    // Drop dead-stamps for this project whose keys came back (e.g. Project Undo) or disappeared.
                    if (!g_deadStamps.empty()) {
                        size_t w = 0;
                        for (size_t r = 0; r < g_deadStamps.size(); ++r) {
                            const auto& s = g_deadStamps[r];
                            if (s.pd != pd || containsKey(deadPending, s.key) || containsKey(deadStaged, s.key))
                                g_deadStamps[w++] = s;
                        }
                        g_deadStamps.resize(w);
                    }

                    // 1. Unbound rack keys always prune immediately (their VstCtrlEffect is alive, so
                    //    g_origCommitIdle / commitKey would otherwise create invisible ghost actions).
                    for (const auto& k : unboundPending)
                        g_erasePendingKey(pd + kOffProjPendingHead, &k);
                    for (const auto& k : unboundStaged)
                        eraseStagedKey(pd, k);

                    // 2. Dead keys prune immediately on demand if any live key is ready to commit,
                    //    or after kDeadKeyGraceMs when idle (W-a).
                    bool demandPrune = hasLivePendingReady || (editingCount == 0 && !liveStaged.empty());
                    if (!deadPending.empty() || !deadStaged.empty()) {
                        uint64_t nowMs = GetTickCount64();
                        std::vector<ValueKey> deadToErasePending;
                        std::vector<ValueKey> deadToEraseStaged;

                        for (const auto& k : deadPending) {
                            bool expired = recordAndCheckDeadGrace(pd, k, nowMs);
                            if (demandPrune || expired)
                                deadToErasePending.push_back(k);
                        }
                        for (const auto& k : deadStaged) {
                            bool expired = recordAndCheckDeadGrace(pd, k, nowMs);
                            if (demandPrune || expired)
                                deadToEraseStaged.push_back(k);
                        }

                        for (const auto& k : deadToErasePending) {
                            g_erasePendingKey(pd + kOffProjPendingHead, &k);
                            removeDeadStamp(pd, k);
                        }
                        for (const auto& k : deadToEraseStaged) {
                            eraseStagedKey(pd, k);
                            removeDeadStamp(pd, k);
                        }
                    }

                    // 3. If pending is now empty and live, bound keys remain in staged (e.g. a dead/unbound
                    //    pending key was pruned while live keys were already staged), flush staged via
                    //    Cubase's own commitKey (0x2CF2A30 skips moving absent pending key and commits the
                    //    cleaned staged set). If staged was emptied by pruning, do nothing (C1).
                    if (g_commitKey && !liveStaged.empty() &&
                        *reinterpret_cast<const uint64_t*>(pd + kOffProjPendingSize) == 0 &&
                        *reinterpret_cast<const uint64_t*>(pd + kOffProjStagedSize) > 0) {
                        g_commitKey(tracker, &liveStaged[0]);
                    }
                }
            }
        }
    }

    g_origCommitIdle(tracker);
    g_inCommit = false;
    if (g_active.load(std::memory_order_acquire))
        postCommit(tracker);
}

// Detour 5/6: GDeviceChange::doUndo / doRedo (run inside Cubase's SystemCallScope, see 0x2CF9840 / 0x2CF8DD0).
uint64_t __fastcall hkDoUndo(void* change) { return handleHistoryStep(change, 1, g_origDoUndo); }
uint64_t __fastcall hkDoRedo(void* change) { return handleHistoryStep(change, 2, g_origDoRedo); }

// Detour 7: GDeviceChange deleting destructor: Cubase frees the entry (stack trim, project close).
void* __fastcall hkChangeDtor(void* change, uint32_t flags)
{
    if (g_active.load(std::memory_order_acquire))
        forgetChange(change);
    return g_origChangeDtor(change, flags);
}

// Detour 10 (0.4): GDeviceChange::formatName(change), called by commitKey right after initFromInstanceId. A change that joined a group
// flagged `retitle` renames its action.
using FormatNameFn = void (__fastcall*)(void* change);
FormatNameFn g_origFormatName = nullptr;
void __fastcall hkFormatName(void* change)
{
    g_origFormatName(change);
    if (!g_active.load(std::memory_order_acquire) || !g_carrierOk || !change || !onUiThread() || !g_inCommit) return;
    bool retitle = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_changes.find(change);
        retitle = it != g_changes.end() && it->second->retitle;
    }
    if (retitle) retitleChange(change);
}

// Detour 8: VstCtrlInternalEffect::restartComponent(IComponentHandler* = effect + 0x480, flags).
// A plug-in announcing new values / titles has just switched its state: arm the whole-state capture
// (the entry that follows this burst takes the rolling snapshot as its "before").
int32_t __fastcall hkRestartComponent(void* handler, int32_t flags)
{
    if (g_active.load(std::memory_order_acquire) && handler && (static_cast<uint32_t>(flags) & kRestartValueOrTitle) &&
        onUiThread() && g_setFxDepth == 0) {
        void* dev = static_cast<char*>(handler) - kOffEffectHandler;
        InstKind kind = classifyDevice(dev);
        if (kind != InstKind::None) {
            refreshSettings(GetTickCount64(), 1000);
            bool known = true;
            if (kind == InstKind::Insert) {     // an insert has a table entry (snapshot) only while its editor is open
                std::lock_guard<std::mutex> lk(g_mx);
                auto it = g_devs.find(deviceId(dev));
                known = it != g_devs.end() && it->second.insert;
            }
            if (known && wholeStateAllowed(dev, kind == InstKind::Insert)) {
                if (g_carrierOk) onCarrierTrigger(dev, deviceId(dev), deviceClassId(dev), flags);      // first: it takes the before-state, onSwitchTrigger marks the snapshot stale
                onSwitchTrigger(deviceId(dev), deviceClassId(dev), BlobPtr(), false, kind == InstKind::Insert);
            }
        }
    }
    return g_origRestartComponent(handler, flags);
}

// Detour 9: VstCtrlInternalEffect::loadPreset (Cubase's own preset load path): the state at entry is exact.
uint64_t __fastcall hkLoadPreset(void* effect, void* stream, void* name, void* a4, void* a5)
{
    uint64_t id = 0;
    InstKind kind = InstKind::None;
    if (g_active.load(std::memory_order_acquire) && effect && onUiThread() && g_setFxDepth == 0)
        kind = classifyDevice(effect);
    if (kind != InstKind::None) {
        refreshSettings(GetTickCount64(), 1000);
        if (wholeStateAllowed(effect, kind == InstKind::Insert)) {
            id = deviceId(effect);
            bool overCap = false;
            {   // an instrument whose state was over the cap is not read in full again on every load
                std::lock_guard<std::mutex> lk(g_mx);
                auto it = g_devs.find(id);
                overCap = it != g_devs.end() && it->second.lastBytes > g_capState;
                auto oc = g_overCapIns.find(id);
                if (oc != g_overCapIns.end()) {
                    // skipped once, then forgotten: the next load of this insert reads it again, so one that is small again carries a state
                    if (!overCap) overCap = oc->second > g_capState;
                    g_overCapIns.erase(oc);
                }
            }
            bool big = false;
            if (overCap)
                g_H->log(g_H, CU_LOG_INFO, "preset undo: dev %llx was over the per-state cap, loadPreset does not read it in full",
                         static_cast<unsigned long long>(id));
            BlobPtr exact = overCap ? BlobPtr() : captureState(effect, id, &big);
            if (exact) onSwitchTrigger(id, exact->cls, exact, true, kind == InstKind::Insert);
            else id = 0;
        }
    }
    // the load is over (also when it throws): late edits of its burst still count (kBurstStartMs from now), the snapshot is stale
    struct LoadDone {
        uint64_t id;
        ~LoadDone()
        {
            if (!id) return;
            uint64_t now = GetTickCount64();
            std::lock_guard<std::mutex> lk(g_mx);
            auto it = g_devs.find(id);
            if (it != g_devs.end()) { it->second.inLoad = false; it->second.swMs = now; it->second.lastEventMs = now; it->second.dirty = true; }
        }
    } done{ id };
    return g_origLoadPreset(effect, stream, name, a4, a5);
}

} // namespace

extern "C" CU_EXPORT int CubaysModMain(const CuHost* host)
{
    if (!host || host->apiVersion < 1 ||
        host->structSize < offsetof(CuHost, hookSymbol) + sizeof(host->hookSymbol))
        return 1;
    g_H = host;

    // Refuse to patch any Cubase build whose struct offsets/vslots have not been verified.
    if (!host->hostVersion || std::strcmp(host->hostVersion, kVerifiedBuild) != 0) {
        g_H->log(g_H, CU_LOG_WARN,
                 "inactive: Cubase %s is not verified for vst-history (expected %s)",
                 host->hostVersion ? host->hostVersion : "(unknown)", kVerifiedBuild);
        return 1;
    }

    if (!host->resolve || !host->vtable || !host->hookSymbol) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: layer-3 internals API unavailable");
        return 1;
    }

    initHostCodeRanges();
    if (g_codeRangeCount == 0) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to enumerate host executable sections");
        return 1;
    }

    // Resolve every required named symbol before installing any hook.
    void* symShouldTrack = host->resolve("MixerHistory::shouldTrack");
    void* symInitInst    = host->resolve("MixerHistory::GDeviceChange::initFromInstanceId");
    void* symSynthSetFx  = host->resolve("ASynthSlot::setFx");
    void* symCommitIdle  = host->resolve("MixerHistory::TrackedCallListener::commitIdle");
    void* symDoUndo      = host->resolve("MixerHistory::GDeviceChange::doUndo");
    void* symDoRedo      = host->resolve("MixerHistory::GDeviceChange::doRedo");
    void* symChangeDtor  = host->resolve("MixerHistory::GDeviceChange::deletingDtor");
    void* symRestart     = host->resolve("VstCtrlInternalEffect::restartComponent");
    void* symLoadPreset  = host->resolve("VstCtrlInternalEffect::loadPreset");
    g_setString          = reinterpret_cast<SetStringFn>(host->resolve("Binding::StringValue::setString"));   // optional: preset name
    g_getProjectData     = reinterpret_cast<GetProjectDataFn>(host->resolve("MixerHistory::TrackedCallListener::getProjectData"));
    g_resolveValueKey    = reinterpret_cast<ResolveValueKeyFn>(host->resolve("MixerHistory::TrackedCallListener::resolveValueKey"));
    g_erasePendingKey    = reinterpret_cast<ErasePendingKeyFn>(host->resolve("MixerHistory::TrackedCallListener::erasePendingKey"));
    g_eraseStagedRange   = reinterpret_cast<EraseStagedRangeFn>(host->resolve("MixerHistory::TrackedCallListener::eraseStagedRange"));
    g_commitKey          = reinterpret_cast<CommitKeyFn>(host->resolve("MixerHistory::TrackedCallListener::commitKey"));
    g_instanceRepository = reinterpret_cast<InstanceRepoFn>(host->resolve("ChangeFollower::instanceRepository"));
    g_fobjectIid         = host->resolve("FObject::iid");
    g_vstMixerPtr        = reinterpret_cast<void* const*>(host->resolve("gVstMixer"));
    g_getOutputChannel   = reinterpret_cast<GetOutputChannelFn>(host->resolve("ASynthSlot::getOutputChannel"));
    g_legoComponents     = reinterpret_cast<LegoComponentsFn>(host->resolve("Lego::components"));
    g_vstHistoryHost     = reinterpret_cast<VstHistoryHostFn>(host->resolve("VstHistoryHost::instance"));

    if (!symShouldTrack || !symInitInst || !symSynthSetFx || !symCommitIdle ||
        !g_getProjectData || !g_resolveValueKey || !g_erasePendingKey || !g_eraseStagedRange ||
        !g_commitKey || !g_instanceRepository || !g_fobjectIid || !g_vstMixerPtr ||
        !g_getOutputChannel || !g_legoComponents || !g_vstHistoryHost ||
        !symDoUndo || !symDoRedo || !symChangeDtor || !symRestart || !symLoadPreset) {
        g_H->log(g_H, CU_LOG_ERROR,
                 "inactive: missing symbol(s) (shouldTrack=%p initInst=%p setFx=%p commitIdle=%p "
                 "projData=%p resKey=%p eraseKey=%p eraseStaged=%p commitKey=%p repo=%p fobjIid=%p "
                 "vstMixer=%p getOutCh=%p lego=%p histHost=%p doUndo=%p doRedo=%p changeDtor=%p restart=%p loadPreset=%p)",
                 symShouldTrack, symInitInst, symSynthSetFx, symCommitIdle,
                 (void*)g_getProjectData, (void*)g_resolveValueKey, (void*)g_erasePendingKey,
                 (void*)g_eraseStagedRange, (void*)g_commitKey, (void*)g_instanceRepository,
                 g_fobjectIid, (const void*)g_vstMixerPtr, (void*)g_getOutputChannel,
                 (void*)g_legoComponents, (void*)g_vstHistoryHost,
                 symDoUndo, symDoRedo, symChangeDtor, symRestart, symLoadPreset);
        return 1;
    }
    if (!host->settingGet) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: settings API unavailable");
        return 1;
    }

    // 0.3 insert effects need two more host functions (the "ActionFlags" attribute read of Cubase's own plug-in undo,
    // 0x1616100 / 0x3A9B960 on 16.0.5.174), found by byte pattern. Without them (or with an unexpected vtable) the mod
    // runs as 0.2.1: instruments only.
    bool insertsOk = false;
    if (host->structSize >= offsetof(CuHost, findPattern) + sizeof(host->findPattern) && host->findPattern) {
        g_findAttribute = reinterpret_cast<FindAttributeFn>(host->findPattern(
            "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 70 48 8B FA 48 8B D9 48 83 39 00 75 14 33 C0 4C 8D 5C 24 70"));
        g_attributeInt = reinterpret_cast<AttributeIntFn>(host->findPattern(
            "48 83 EC 28 F6 41 18 01 74 09 48 8B 41 10 48 83 C4 28 C3 E8 ? ? ? ? 48 85 C0 74 27 41 B0 01"));
        const void* vtPlugSlot = host->vtable(".?AVAPluginSlot@Steinberg@@", 0);
        const void* vtChannel  = host->vtable(".?AVVSTChannel@Steinberg@@", 0);
        insertsOk = g_findAttribute && g_attributeInt &&
                    checkVtableSlot(vtPlugSlot, kVslotSlotDevice, "APluginSlot", CU_LOG_WARN) &&
                    checkVtableSlot(vtPlugSlot, kVslotGetParent, "APluginSlot", CU_LOG_WARN) &&
                    checkVtableSlot(vtChannel, kVslotChildCount, "VSTChannel", CU_LOG_WARN) &&
                    checkVtableSlot(vtChannel, kVslotChildAt, "VSTChannel", CU_LOG_WARN);
        if (!insertsOk)
            g_H->log(g_H, CU_LOG_WARN, "insert effects not covered: attribute functions %s / %s, or an unexpected vtable (see above)",
                     g_findAttribute ? "found" : "NOT found", g_attributeInt ? "found" : "NOT found");
    }
    // The attribute functions alone are what the plug-in window check of the History entries for loads (0.4) needs: they stay when only the
    // insert vtable checks failed.
    if (!(g_findAttribute && g_attributeInt)) { g_findAttribute = nullptr; g_attributeInt = nullptr; }
    g_insertsOk = insertsOk;

    // 0.4 History entries for plug-in loads: the symbols of our block in symbols.cpp (construction calls of commitKey), the
    // vtables of the objects, bounded vtable checks. Whatever is missing turns off this part only.
    {
        struct Need { const char* name; void* dst; };
        CarrierApi& c = g_car;
        const Need needs[] = {
            { "Cubase::allocate",                                  &c.alloc },
            { "MixerHistory::GDeviceAction::ctor",                 &c.actionCtor },
            { "MixerHistory::GDeviceChange::baseCtor",             &c.changeBaseCtor },
            { "FString::ctor",                                     &c.fstringCtor },
            { "MixerHistory::GDeviceChange::initMember68",         &c.member68 },
            { "MixerHistory::GDeviceChange::initMember88",         &c.member88 },
            { "MixerHistory::GDeviceChange::initMemberA8",         &c.memberA8 },
            { "MixerHistory::GDeviceChange::initMemberC8",         &c.memberC8 },
            { "MixerHistory::GDeviceChange::initMember108",        &c.member108 },
            { "MixerHistory::GDeviceChange::formatName",           &c.formatName },
            { "GAction::append",                                   &c.append },
            { "GAction::setTitle",                                 &c.setTitle },
            { "GAction::commitStep",                               &c.commitStep },
            { "MixerHistory::GDeviceAction::pushToUndoManager",    &c.pushToUndo },
        };
        std::string missing;
        for (const auto& n : needs) {
            void* p = host->resolve(n.name);
            if (!p) { missing += missing.empty() ? "" : ", "; missing += n.name; }
            *static_cast<void**>(n.dst) = p;
        }
        c.vtChange0  = host->vtable(".?AVGDeviceChange@MixerHistory@Steinberg@@", 0);
        c.vtChange10 = host->vtable(".?AVGDeviceChange@MixerHistory@Steinberg@@", 0x10);
        c.vtFString  = host->vtable(".?AVFString@Steinberg@@", 0);
        const void* vtHistHost = host->vtable(".?AUVstHistoryHost@History@Vst@Steinberg@@", static_cast<uint32_t>(kOffHistHostIface));
        const void* vtSvc      = host->vtable(".?AVVstHistoryServiceDefault@History@Vst@Steinberg@@", 0x10);
        const void* vtIntEff   = host->vtable(".?AVVstCtrlInternalEffect@Steinberg@@", 0);
        const void* vtVal      = host->vtable(".?AVValue@Binding@Steinberg@@", 0);
        const void* vtCh       = host->vtable(".?AVGDeviceChange@MixerHistory@Steinberg@@", 0);
        bool vtOk = c.vtChange0 && c.vtChange10 && c.vtFString &&
                    checkVtableSlot(vtHistHost, kVslotHistMakeValue,   "VstHistoryHost+0x10",   CU_LOG_WARN) &&
                    checkVtableSlot(vtSvc,      kVslotHistAddState,    "VstHistoryServiceDefault+0x10", CU_LOG_WARN) &&
                    checkVtableSlot(vtIntEff,   kVslotEffectFindValue, "VstCtrlInternalEffect", CU_LOG_WARN) &&
                    checkVtableSlot(vtVal,      kVslotIsAutomatable,   "Binding::Value",        CU_LOG_WARN) &&
                    checkVtableSlot(vtCh,       27,                    "GDeviceChange",         CU_LOG_WARN) &&
                    checkVtableSlot(static_cast<const void*>(c.vtFString), 0, "FString",        CU_LOG_WARN);
        bool editorOk = g_findAttribute && g_attributeInt;      // a load counts only while the plug-in's own window is open
        g_carrierOk = missing.empty() && vtOk && editorOk;
        if (!g_carrierOk)
            g_H->log(g_H, CU_LOG_WARN, "History entries for plug-in loads not available (missing symbols: %s; vtables %s; plug-in window check (the two attribute functions) %s); everything else runs as usual",
                     missing.empty() ? "none" : missing.c_str(), vtOk ? "ok" : "NOT ok", editorOk ? "ok" : "NOT found");
    }

    // Bounded startup validation of key named host class vtable slots (D1; dynamic runtime calls on
    // arbitrary PDeviceNode / Binding::Value / FNode subclasses rely on the pinned build's base ABI, D-c).
    const void* vtEffect   = host->vtable(".?AVVstCtrlEffect@Steinberg@@", 0);
    const void* vtSynth    = host->vtable(".?AVASynthSlot@Steinberg@@", 0);
    const void* vtFolder   = host->vtable(".?AVASlotFolder@Steinberg@@", 0);
    const void* vtDevNode  = host->vtable(".?AVPDeviceNode@Steinberg@@", 0);
    const void* vtInstCh   = host->vtable(".?AVVstInstrumentChannel@Steinberg@@", 0);
    const void* vtSynthCh  = host->vtable(".?AVVSTSynthChannel@Steinberg@@", 0);
    const void* vtSynthIns = host->vtable(".?AVVSTSynthChannel@Steinberg@@", static_cast<uint32_t>(kOffDeviceIInstance));
    const void* vtDevIns   = host->vtable(".?AVPDeviceNode@Steinberg@@", static_cast<uint32_t>(kOffDeviceIInstance));
    const void* vtValue    = host->vtable(".?AVValue@Binding@Steinberg@@", 0);
    const void* vtRepo     = host->vtable(".?AUInstanceRepository@ChangeFollower@Steinberg@@", 0x10);
    const void* vtContext  = host->vtable(".?AVContext@Components@Lego@Steinberg@@", 0);
    const void* vtTransp   = host->vtable(".?AVTGTransport@Transport@Steinberg@@", 0);
    const void* vtStudio   = host->vtable(".?AVPStudio@Steinberg@@", 0);
    const void* vtHistSvc  = host->vtable(".?AVVstHistoryServiceDefault@History@Vst@Steinberg@@", 0x10);
    const void* vtValState = host->vtable(".?AUValueState@History@Vst@Steinberg@@", 0x10);
    const void* vtIntEffect = host->vtable(".?AVVstCtrlInternalEffect@Steinberg@@", 0);
    const void* vtValueIf   = host->vtable(".?AVValue@Binding@Steinberg@@", static_cast<uint32_t>(kOffValueIface));

    if (!checkVtableSlot(vtEffect,   kVslotQueryInterface,    "VstCtrlEffect") ||
        !checkVtableSlot(vtEffect,   kVslotRelease,           "VstCtrlEffect") ||
        !checkVtableSlot(vtEffect,   kVslotIsTypeOf,          "VstCtrlEffect") ||
        !checkVtableSlot(vtEffect,   kVslotGetParent,         "VstCtrlEffect") ||
        !checkVtableSlot(vtSynth,    kVslotIsTypeOf,          "ASynthSlot") ||
        !checkVtableSlot(vtSynth,    kVslotGetParent,         "ASynthSlot") ||
        !checkVtableSlot(vtFolder,   kVslotIsTypeOf,          "ASlotFolder") ||
        !checkVtableSlot(vtDevNode,  kVslotIsTypeOf,          "PDeviceNode") ||
        !checkVtableSlot(vtDevNode,  kVslotGetParent,         "PDeviceNode") ||
        !checkVtableSlot(vtInstCh,   kVslotIsTypeOf,          "VstInstrumentChannel") ||
        !checkVtableSlot(vtInstCh,   kVslotGetParent,         "VstInstrumentChannel") ||
        !checkVtableSlot(vtSynthCh,  kVslotIsTypeOf,          "VSTSynthChannel") ||
        !checkVtableSlot(vtSynthIns, kVslotQueryInterface,    "VSTSynthChannel+0x50") ||
        !checkVtableSlot(vtSynthIns, kVslotIInstanceGetId,    "VSTSynthChannel+0x50") ||
        !checkVtableSlot(vtDevIns,   kVslotQueryInterface,    "PDeviceNode+0x50") ||
        !checkVtableSlot(vtValue,    kVslotIsAutomatable,     "Binding::Value") ||
        !checkVtableSlot(vtValue,    kVslotIsEditing,         "Binding::Value") ||
        !checkVtableSlot(vtRepo,     kVslotRepoGetInstance,   "ChangeFollower::InstanceRepository+0x10") ||
        !checkVtableSlot(vtContext,  kVslotContextGetStudio,  "Lego::Components::Context") ||
        !checkVtableSlot(vtContext,  kVslotContextGetTransp,  "Lego::Components::Context") ||
        !checkVtableSlot(vtTransp,   kVslotTranspGetTimeSec,  "Transport::TGTransport") ||
        !checkVtableSlot(vtStudio,   kVslotStudioFindDevice,  "PStudio") ||
        !checkVtableSlot(vtHistSvc,  kVslotHistGetState,      "VstHistoryServiceDefault+0x10") ||
        !checkVtableSlot(vtValState, kVslotRelease,           "Vst::History::ValueState+0x10") ||
        !checkVtableSlot(vtValState, kVslotValStateGetInstId, "Vst::History::ValueState+0x10") ||
        !checkVtableSlot(vtValState, kVslotStateAsValue,      "Vst::History::ValueState+0x10") ||
        !checkVtableSlot(vtIntEffect, kVslotIsTypeOf,         "VstCtrlInternalEffect") ||
        !checkVtableSlot(vtValueIf,  kVslotValueGetNorm,      "Binding::Value+0x10") ||
        !checkVtableSlot(vtIntEffect, kVslotEffectResync,     "VstCtrlInternalEffect") ||
        !checkVtableSlot(vtSynth,    kVslotSlotDevice,        "ASynthSlot") ||
        !checkVtableSlot(vtFolder,   kVslotChildCount,        "ASlotFolder") ||
        !checkVtableSlot(vtFolder,   kVslotChildAt,           "ASlotFolder") ||
        !checkVtableSlot(vtInstCh,   kVslotChildCount,        "VstInstrumentChannel") ||
        !checkVtableSlot(vtInstCh,   kVslotChildAt,           "VstInstrumentChannel")) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: vtable layout check failed");
        return 1;
    }

    // All preconditions passed; install detours. g_active stays false until all 9 succeed,
    // so if an OS/MinHook error occurs mid-install, any earlier detour is a pure pass-through
    // (CuHost does not expose unhook/transactional hook rollback; see D3).
    if (host->hookSymbol(host, "MixerHistory::shouldTrack",
                         reinterpret_cast<void*>(&hkShouldTrack),
                         reinterpret_cast<void**>(&g_origShouldTrack)) != 0) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to hook MixerHistory::shouldTrack");
        return 1;
    }

    if (host->hookSymbol(host, "MixerHistory::GDeviceChange::initFromInstanceId",
                         reinterpret_cast<void*>(&hkInitFromInstanceId),
                         reinterpret_cast<void**>(&g_origInitFromInstId)) != 0) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to hook MixerHistory::GDeviceChange::initFromInstanceId");
        return 1;
    }

    if (host->hookSymbol(host, "ASynthSlot::setFx",
                         reinterpret_cast<void*>(&hkSynthSetFx),
                         reinterpret_cast<void**>(&g_origSynthSetFx)) != 0) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to hook ASynthSlot::setFx");
        return 1;
    }

    if (host->hookSymbol(host, "MixerHistory::TrackedCallListener::commitIdle",
                         reinterpret_cast<void*>(&hkCommitIdle),
                         reinterpret_cast<void**>(&g_origCommitIdle)) != 0) {
        g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to hook MixerHistory::TrackedCallListener::commitIdle");
        return 1;
    }

    struct { const char* name; void* detour; void** orig; } extra[] = {
        { "MixerHistory::GDeviceChange::doUndo",       reinterpret_cast<void*>(&hkDoUndo),           reinterpret_cast<void**>(&g_origDoUndo) },
        { "MixerHistory::GDeviceChange::doRedo",       reinterpret_cast<void*>(&hkDoRedo),           reinterpret_cast<void**>(&g_origDoRedo) },
        { "MixerHistory::GDeviceChange::deletingDtor", reinterpret_cast<void*>(&hkChangeDtor),       reinterpret_cast<void**>(&g_origChangeDtor) },
        { "VstCtrlInternalEffect::restartComponent",   reinterpret_cast<void*>(&hkRestartComponent), reinterpret_cast<void**>(&g_origRestartComponent) },
        { "VstCtrlInternalEffect::loadPreset",         reinterpret_cast<void*>(&hkLoadPreset),       reinterpret_cast<void**>(&g_origLoadPreset) },
    };
    for (auto& h : extra) {
        if (host->hookSymbol(host, h.name, h.detour, h.orig) != 0) {
            g_H->log(g_H, CU_LOG_ERROR, "inactive: failed to hook %s", h.name);
            return 1;
        }
    }

    if (g_carrierOk && host->hookSymbol(host, "MixerHistory::GDeviceChange::formatName",
                                        reinterpret_cast<void*>(&hkFormatName), reinterpret_cast<void**>(&g_origFormatName)) != 0) {
        g_origFormatName = nullptr;
        g_H->log(g_H, CU_LOG_WARN, "could not hook GDeviceChange::formatName: History entries for plug-in loads off");
        g_carrierOk = false;
    }

    g_active.store(true, std::memory_order_release);
    if (host->subscribe) host->subscribe(host, &onHostEvent, nullptr);   // project closed / switched: free the states of devices that are gone
    g_H->log(g_H, CU_LOG_INFO,
             "active on Cubase %s (track + F11 rack instruments in MixConsole History, whole-preset Undo on, insert effects %s, History entries for plug-in loads %s, caps %zu B / %zu B)",
             host->hostVersion, g_insertsOk ? "covered" : "NOT covered", g_carrierOk ? "available" : "NOT available", g_capState, g_capTotal);
    return 0;
}

extern "C" CU_EXPORT void CubaysModExit(void)
{
    g_active.store(false, std::memory_order_release);
    // Leave g_deadStamps untouched so it stays strictly UI-thread only (R2-N2; hotReload is false).
}
