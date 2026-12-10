// Horse-relative riding controls: on ground mounts, replaces the camera direction vectors in
// ClientInputActorComponent's per-frame update with the mount's, so move input is resolved against the mount's facing.
// Also tightens forward steering, ramping it in for keys, and removes backward input, which leaves S with a steering input as
// a pivot. S also walks the mount backward from a near stop, or on mounts with a built-in reverse, acts as the game's
// brake key. Tapping S with W held slows the mount by a gait. All of this stops while the taming minigame runs, because
// it needs the game's own input directions.
//
// F5, or the key set by Toggle under [Keys] in ProperHorseControls.ini, toggles the mod. CameraDetached and TapBrake
// under [Features] turn off the mount-relative controls and the slowdown separately. End, or the key set by Reload under
// [Keys], reads the ini again.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>

#include "safetyhook.hpp"

namespace {

constexpr const char* kVersion = "1.4.2";

// A code signature with ?? for bytes that vary, and the target's distance from its first byte, which must be literal.
// tools/check_lookups.py runs the same lookups on saved exes, so change both together.
struct Signature {
    const char* text;
    int distance;
};

// Inside ClientInputActorComponent's update, right after it copies the camera vectors to +0x154 and +0x160.
constexpr Signature kHookSiteSignature{
    "4C 8D B7 60 01 00 00 C5 F0 14 C0 C4 C1 7B 11 06 C4 C1 7A 11 5E 08 C5 FB 11 A7 54 01 00 00 89 8F 5C 01 00 00 "
    "49 8B 40 20 48 8B 88 30 12 00 00 48 8B 99 90 00 00 00",
    36};
// In the same update, right before it reads the raw stick from +0x48.
constexpr Signature kStickSiteSignature{
    "FF 50 48 48 8B 08 48 89 4F 48 48 8D 77 50 48 8B 47 48 48 89 06 C5 FA 10 0E C5 FA 10 46 04", 10};
// The chart's key condition check, which reads the key's hash from its condition. The signature starts 14 bytes in,
// because another mod hooks the function's first bytes at runtime.
constexpr Signature kKeyCheckSignature{
    "48 8B 48 68 48 8B 81 B0 01 00 00 80 B8 79 01 00 00 00 75 ?? 48 8B 05 ?? ?? ?? ?? 48 8B 88 D8 00 00 00 "
    "48 8B 41 20 83 78 28 00 77 04 33 C9 EB 08 48 8B 40 20 48 8B 48 10 48 8B 01 FF 50 40",
    -14};
constexpr uint8_t kKeyCheckBytes[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x02, 0x8B, 0x50, 0x08};
// A call to the function that returns the chart condition handler table, in the code that checks a condition type is
// below the type count and indexes the table by type - 0x83. The count is a wildcard, because updates add types.
constexpr Signature kConditionTableCallSignature{
    "E8 ?? ?? ?? ?? 81 FB ?? ?? 00 00 73 ?? 8D 8B 7D FF FF FF 48 8D 1C CD 00 00 00 00 48 83 3C 03 00", 0};
constexpr size_t kKeyConditionSlot = 0xEA - 0x83;
// ClientCharacterControlActorComponent's method that returns the chart's cached result for a condition type below 0x83,
// read from [component+0xD0] + 8 + type.
constexpr Signature kCachedConditionSignature{
    "48 89 5C 24 10 57 48 83 EC 20 8B DA 48 8B F9 48 8B 41 08 48 8D 50 08 33 C9 48 85 C0 48 0F 44 D1 48 8B 12 "
    "48 8D 4C 24 30 E8 ?? ?? ?? ?? 90 48 8D 05 ?? ?? ?? ?? 80 3C 03 01 74 ?? 48 8B 4F 08 E8 ?? ?? ?? ?? 84 C0 75 ?? "
    "B3 02 EB ?? 48 8B 87 D0 00 00 00 0F B6 5C 18 08",
    0};
// How many of ClientCharacterControlActorComponent's vtable slots to search for the cached condition method.
constexpr size_t kControlVtableSlots = 200;
// The first condition type the chart's handler table covers. Types below it are read through the cached method.
constexpr uint32_t kFirstTableCondition = 0x83;
// The chart condition token T10, "no move input", which every ride chart tests on its branches into slowing.
constexpr uint32_t kConditionNoInput = 0x10;
// The chart condition token TE, probably "move input", which the horse's slowing states test on their branches back up to
// a gait.
constexpr uint32_t kConditionMoveInput = 0x0E;
// The chart condition token T66, on which every non-horse land ride chart moves down one gait when Shift isn't held.
constexpr uint32_t kConditionStepDown = 0x66;
constexpr uint32_t kKeyBrakeHash = 0x377B9DB8;
// The input object's vtable slot that takes a key hash and returns whether the key is held.
constexpr size_t kKeyQuerySlot = 8;
// Chart condition handlers return 0 when the condition holds.
constexpr uint8_t kConditionHolds = 0;
constexpr uint8_t kConditionFails = 1;
// mov rax,[rip+x]; mov rcx,[rax+0x30], which loads the WorldSystem global far more often than any other global.
constexpr const char* kWorldReferenceSignature = "48 8B 05 ?? ?? ?? ?? 48 8B 48 30";
constexpr int kWorldMinRatio = 3;
// mov r,[r+0x68]; mov r,[r+0x40]; mov r,[r+0x140]; mov r,[r+disp32]: the actor's chain to its physics object, which
// LookupPhysicsSlot counts by disp32. An unaligned pointer 0x11 past the physics object is loaded as often, so only
// 8-aligned 64-bit loads count.
constexpr const char* kPhysicsChainSignature = "8B ?? 68 ?? 8B ?? 40 ?? 8B ?? 40 01 00 00 ?? 8B ?? ?? ?? 00 00";
constexpr size_t kPhysicsChainRex = 14;
constexpr size_t kPhysicsChainDisplacement = 17;
// The class name in RTTI for UIGamePlayControlRootMiniGameRodeo's vtable.
constexpr const char* kClassRodeoUi = ".?AVUIGamePlayControlRootMiniGameRodeo@uiCommonScript@pa@@";
// Each constructor's lea rax,[rip+vtable]; mov [obj],rax and its first field stores, for classes the exe has no RTTI
// for. The distance is to the lea.
constexpr Signature kActorManagerVtableSignature{"48 8D 05 ?? ?? ?? ?? 48 89 07 48 89 77 40 89 77 48 48 89 77 50", 0};
constexpr Signature kVehicleComponentVtableSignature{
    "48 8D 05 ?? ?? ?? ?? 48 89 07 48 89 9F F0 00 00 00 48 C7 87 F8 00 00", 0};
constexpr Signature kControlComponentVtableSignature{
    "48 8D 05 ?? ?? ?? ?? 48 89 07 33 C9 48 89 8F B8 00 00 00 48 89 8F C0", 0};
// The slot of UIGamePlayControlRootMiniGameRodeo's vtable that the game calls every frame while the minigame is open and
// at no other time.
constexpr size_t kRodeoUiFrameSlot = 47;
constexpr ULONGLONG kRodeoTimeoutMs = 250;

constexpr uint32_t kInput_Actor = 0x08;
constexpr uint32_t kInput_Stick = 0x38;
constexpr uint32_t kInput_RawStick = 0x48;
constexpr uint32_t kInput_MoveAngle = 0x88;
constexpr uint32_t kInput_MoveAngleRelative = 0x8C;
constexpr uint32_t kInput_CameraForward = 0x154;
constexpr uint32_t kInput_CameraRight = 0x160;

// A land mount's package, its default backward walk speed in m/s, whether S reverses it with the game's brake key instead
// of the backward walk, whether its chart steps down one gait on T66, and the backward walk speed in use, which
// LoadSettings sets from ProperHorseControls.ini.
struct GroundMount {
    const char* package;
    float defaultBackwardSpeed;
    bool brakeReverse = false;
    bool stepDown = true;
    float backwardSpeed = defaultBackwardSpeed;
};

// Water mounts, the dragon and machines are left out. The elephant's, the wagon's and other wolf packages' speeds are
// untuned.
GroundMount g_groundMounts[] = {
    {"CD_R0001_Horse", 1.0f, false, false}, {"CD_M0002_Camel", 1.9f},
    {"CD_M0002_Reindeer", 1.2f},       {"CD_M0002_Elephant", 1.0f},
    {"CD_M0002_BattleBoar", 1.6f},     {"CD_M0002_Bear", 1.8f},
    {"CD_M0002_Wolf", 1.8f},           {"CD_M0002_Wolf_Elite", 1.7f},
    {"CD_M0002_Wolf_Elite_Big", 1.8f}, {"CD_M0002_Wolf_Boss", 1.8f},
    {"CD_R0034_Iguana", 1.2f},         {"CD_R0035_CarmaBirdsaurus", 1.6f},
    {"CD_M0003_CucuBird", 1.0f},       {"CD_R0012_Wagon_0001", 1.0f, true, false},
};

// The widest angle TightenSteering turns the stick to, in radians, which keeps some forward input at every bias.
constexpr float kMaxSteerAngle = 85.0f / 57.29578f;
// The highest LowSpeed and HighSpeed accepted from the ini, in m/s.
constexpr float kSteerSpeedMax = 20.0f;
constexpr float kKeyRampMsMax = 500.0f;
// The shortest steering ramp below kStandingSpeed m/s, whatever KeyRampMs is, because W with A or D pressed together
// from standing with a shorter ramp can stick the mount turning on the spot.
constexpr float kStandingRampMs = 100.0f;
constexpr float kStandingSpeed = 0.2f;
// A raw stick below this Y counts as backward input. Above it, a negative Y is cleared so that it steers like A or D.
constexpr float kBackwardStickY = -0.5f;
// Converts a speed in m/s to the rate added to the position, because every mount tested moves at about twice its rate.
constexpr float kBackwardRatePerSpeed = 0.5f;
constexpr float kBackwardSpeedMin = 0.2f;
constexpr float kBackwardSpeedMax = 6.0f;
// Reads as forward input for this long, so that the mount leaves idle for a state that uses the walking blend.
constexpr int kBackwardPulseMs = 150;
// The backward walk starts once the mount is below this speed in m/s, which is near the end of a stop.
constexpr float kBackwardMaxStartSpeed = 0.2f;
// A full steering input leaves the walking blend for a forward walk. This size stays in the blend and curves the path.
constexpr float kBackwardSteer = 0.56f;
// UpdateBackwardRecovery only pulses for a mount above this speed in m/s, which leaves out one held still by a wall. A
// mount with no chart value pulses once it has had none for this long, repeating at this gap.
constexpr float kBackwardLostMinSpeed = 0.3f;
constexpr ULONGLONG kBackwardLostDelayMs = 200;
constexpr ULONGLONG kBackwardLostGapMs = 500;
// Low 16 bits of the horse's chart state pointer during the walk, which stay the same between sessions.
constexpr uint16_t kStateWalkStart = 0xA37D;
constexpr uint16_t kStateWalk = 0xA73F;
constexpr uint16_t kStateWalkSteer = 0xA56E;
// Minimum time between pulses that return the horse to the walk state, in case a pulse doesn't get it there.
constexpr ULONGLONG kBackwardRecoveryGapMs = 1000;
// UpdateBrakeGap only starts at or above this speed in m/s, ends after this long at the latest, and treats a sideways
// stick above this size as steering, which leaves room for a gamepad pulled back slightly off center.
constexpr float kBrakeGapMinSpeed = 1.0f;
constexpr ULONGLONG kBrakeGapMaxMs = 3000;
constexpr float kBrakeGapSteerX = 0.3f;
// UpdateBrakeGap ends below this speed in m/s, so that forward input works again once the mount has stopped.
constexpr float kBrakeGapStopSpeed = 0.3f;
// A step down expects the chart to move this long after the state's first kStepDownStateMs, which its TBA(0.5,4) waits
// for, and otherwise slows the mount instead.
constexpr ULONGLONG kStepDownStateMs = 500;
constexpr ULONGLONG kStepDownWaitMs = 200;
// Input that started a step down counts as held, and steps down the next gait, once it has been down this long, so that a
// tap still down when the chart moves drops one gait only.
constexpr ULONGLONG kHoldBrakeMs = 500;
// After a step down from S or a stick pulled back, the chart keeps reading move input for at most this long while it's
// held, so that holding it still slows the mount.
constexpr ULONGLONG kHoldInputMs = 500;
// A gap on g_brakeMount that starts above this chart value can end early, below this speed in m/s.
constexpr float kBrakeMountLowValue = 4.0f;
constexpr float kBrakeMountEndSpeed = 5.0f;

constexpr float kMissing = -9999.0f;
constexpr float kRadToDeg = 57.29578f;
constexpr float kHalfPi = 1.5707964f;

struct Vec3 {
    float x, y, z;
};

struct Ride {
    uintptr_t rider = 0;
    uintptr_t mount = 0;
    uint32_t mountKey = 0;
    bool mounted = false;
    bool haveForward = false;
    bool forwardFromMount = false;
    Vec3 axisZ{};
};

// Latest values from one input component, for logging.
struct InputSample {
    std::atomic<uintptr_t> actor{0};
    std::atomic<float> stickX{0}, stickY{0}, angle{0}, relative{0}, cameraYaw{kMissing}, targetYaw{kMissing};
    std::atomic<bool> applied{false};
};

FILE* g_log = nullptr;
std::wstring g_logPath;
bool g_logging = false;
FILE* g_csv = nullptr;
uintptr_t g_base = 0;
// Offsets from g_base, set by RunLookups before the hooks are installed.
uintptr_t g_worldSystemSlot = 0;
// The physics object's offset in the object at [[[actor+0x68]+0x40]+0x140].
uint32_t g_physicsSlot = 0;
uintptr_t g_vtActorManager = 0;
uintptr_t g_vtVehicleComponent = 0;
uintptr_t g_vtRodeoUi = 0;
uintptr_t g_hookSite = 0;
uintptr_t g_stickSite = 0;
uintptr_t g_keyCheck = 0;
uintptr_t g_conditionTableCall = 0;
// The cached condition method and its slot in ClientCharacterControlActorComponent's vtable.
uintptr_t g_cachedCondition = 0;
uintptr_t* g_cachedConditionSlot = nullptr;
std::atomic<bool> g_enabled{true};
// The number of owners in g_suspendOwners. RidingGroundMount reads it without g_suspendLock.
std::atomic<int> g_suspendCount{0};
// Names of the mods holding the mod off through PHC_SetSuspended, guarded by g_suspendLock. An empty string is a free
// entry.
constexpr size_t kMaxSuspendOwners = 16;
constexpr size_t kSuspendOwnerSize = 32;
char g_suspendOwners[kMaxSuspendOwners][kSuspendOwnerSize] = {};
SRWLOCK g_suspendLock = SRWLOCK_INIT;
// The virtual-key code that toggles the mod, set by LoadSettings before ModThread's key loop starts.
int g_toggleKey = VK_F5;
int g_reloadKey = VK_END;
InputSample g_samples[2];
SafetyHookMid g_hook;
SafetyHookMid g_stickHook;
std::atomic<uintptr_t> g_groundMount{0};
std::atomic<float> g_mountSpeed{0};
std::atomic<int> g_steerSide{0};
std::atomic<float> g_steerRamp{0};
std::atomic<ULONGLONG> g_steerTick{0};
volatile uint64_t* g_rodeoCalls = nullptr;
std::atomic<float> g_backwardRate{kBackwardRatePerSpeed};
// Whether A and D curve the backward walk and the brake reverse the opposite way.
std::atomic<bool> g_backwardSteerInvert{true};
// Share of the angle from straight back to straight sideways, 0 to 1, within which OnStickRead treats an analog stick as
// straight back, because the game turns a mount at its full rate for any non-zero sideways input.
std::atomic<float> g_reverseDeadzone{0.30f};
// Milliseconds, 0 to kKeyRampMsMax, over which TightenSteering's angle builds up from straight ahead for keys.
std::atomic<float> g_keyRampMs{300.0f};
// TightenSteering's bias at g_lowSpeed m/s and below, blending to g_highSpeedBias at g_highSpeed and above. A bias is
// W+A's angle from straight ahead as a share of 90 degrees.
std::atomic<float> g_lowSpeed{2.2f};
std::atomic<float> g_lowSpeedBias{0.89f};
std::atomic<float> g_highSpeed{4.8f};
std::atomic<float> g_highSpeedBias{0.61f};
// Whether move input is relative to the mount, with tightened steering, the backward walk and the wagon's reverse.
std::atomic<bool> g_cameraDetached{true};
// Whether UpdateBrakeGap can slow the mount.
std::atomic<bool> g_tapBrake{true};
std::atomic<ULONGLONG> g_backwardPulseEnd{0};
std::atomic<bool> g_backwardWanted{false};
std::atomic<bool> g_backwardWalking{false};
// The ground mount that S reverses with the brake key, or 0, and whether S is braking it.
std::atomic<uintptr_t> g_brakeMount{0};
std::atomic<bool> g_braking{false};
// Whether a slowdown is running. While it is, OnCachedCondition answers T10 as holding for the mount, or without it
// OnStickRead zeroes the stick.
std::atomic<bool> g_brakeGap{false};
// The ground mount whose chart steps down one gait on T66, or 0, and whether OnCachedCondition answers T66 as holding
// for it.
std::atomic<uintptr_t> g_stepDownMount{0};
std::atomic<bool> g_stepDown{false};
// Whether OnCachedCondition answers T10 as not holding and TE as holding for g_stepDownMount, so that its chart reads
// move input while S or a stick pulled back zeroes the stick during and after a step down.
std::atomic<bool> g_holdInput{false};
// The mount input component's raw stick before OnStickRead edits it, for logging.
std::atomic<float> g_rawStickX{0}, g_rawStickY{0};

using ConditionHandler = uint8_t (*)(uintptr_t, uintptr_t*, void*, void*, uint8_t, void*, void*);
ConditionHandler g_keyCondition = nullptr;
using CachedConditionRead = uint8_t (*)(uintptr_t, uint32_t, uint8_t, void*);
CachedConditionRead g_cachedConditionRead = nullptr;
// The ground mount's last T10 result, or -1 before the first read, for logging.
std::atomic<int> g_mountNoInput{-1};
// The mount whose condition reads OnCachedCondition last logged, or 0 to log every type's first read again.
std::atomic<uintptr_t> g_conditionLogMount{0};
// The ground mount's ClientInputActorComponent, whose raw stick holds what the update read after OnStickRead's edit.
std::atomic<uintptr_t> g_mountInput{0};

const IMAGE_NT_HEADERS* GameHeaders();
bool KeyDown(int vk);
bool GameFocused();

// Write one timestamped line to g_log, if it's open.
void WriteLogLine(const char* fmt, va_list args) {
    if (!g_log) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    vfprintf(g_log, fmt, args);
    fputc('\n', g_log);
    fflush(g_log);
}

// Create g_log at g_logPath if it isn't open yet, starting with the mod's version and the game's PE timestamp.
void OpenLog() {
    if (g_log) return;
    g_log = _wfsopen(g_logPath.c_str(), L"w", _SH_DENYNO);
    if (!g_log) return;
    fprintf(g_log, "ProperHorseControls %s, base %p, PE timestamp 0x%08X\n", kVersion, reinterpret_cast<void*>(g_base),
            GameHeaders()->FileHeader.TimeDateStamp);
    fflush(g_log);
}

// Write a tracing line, only when Logging is on in the ini.
void Log(const char* fmt, ...) {
    if (!g_logging) return;
    va_list args;
    va_start(args, fmt);
    WriteLogLine(fmt, args);
    va_end(args);
}

// Write a line about something that stops the mod or part of it working, whatever Logging is set to. Only call this from
// ModThread, because it can create the log.
void LogProblem(const char* fmt, ...) {
    OpenLog();
    va_list args;
    va_start(args, fmt);
    WriteLogLine(fmt, args);
    va_end(args);
}

bool SafeRead(uintptr_t addr, void* out, size_t size) {
    __try {
        memcpy(out, reinterpret_cast<const void*>(addr), size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool SafeWrite(uintptr_t addr, const void* in, size_t size) {
    __try {
        memcpy(reinterpret_cast<void*>(addr), in, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <typename T>
bool Read(uintptr_t addr, T& out) {
    return SafeRead(addr, &out, sizeof(T));
}

uintptr_t ReadPtr(uintptr_t addr) {
    uintptr_t p = 0;
    if (!Read(addr, p) || p < 0x10000 || p >= 0x7FFFFFFFFFFF) return 0;
    return p;
}

bool Finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

float YawDeg(float x, float z) { return std::atan2(x, z) * kRadToDeg; }

bool HasVtable(uintptr_t obj, uintptr_t rva) {
    uintptr_t vt = 0;
    return Read(obj, vt) && vt == g_base + rva;
}

// Return the actor for `key` from the ClientActorManager hash table, or 0.
uintptr_t FindActor(uintptr_t manager, uint32_t key) {
    const uintptr_t table = ReadPtr(manager + 0x08);
    if (!table) return 0;
    uint32_t buckets = 0;
    if (!Read(table + 0x88, buckets) || buckets == 0 || buckets > (1u << 24)) return 0;
    const uintptr_t bucketBase = ReadPtr(table + 0x98);
    const uintptr_t nodes = ReadPtr(table + 0xA0);
    if (!bucketBase || !nodes) return 0;
    const uintptr_t bucket = bucketBase + static_cast<uintptr_t>(key % buckets) * 0x100;
    uint32_t count = 0;
    if (!Read(bucket, count)) return 0;
    for (uint32_t i = 0; i < count && i < 31; ++i) {
        uint32_t k = 0, idx = 0;
        if (!Read(bucket + 8 + i * 8, k) || k != key) continue;
        if (!Read(bucket + 0xC + i * 8, idx)) return 0;
        const uintptr_t node = ReadPtr(nodes + static_cast<uintptr_t>(idx) * 8);
        return node ? ReadPtr(node + 0x08) : 0;
    }
    return 0;
}

// Return an actor's physics object, or 0.
uintptr_t PhysicsObject(uintptr_t actor) {
    const uintptr_t components = ReadPtr(actor + 0x68);
    const uintptr_t control = components ? ReadPtr(components + 0x40) : 0;
    const uintptr_t inner = control ? ReadPtr(control + 0x140) : 0;
    return inner ? ReadPtr(inner + g_physicsSlot) : 0;
}

// Read the Z axis and position of an actor's physics object.
bool ReadPhysics(uintptr_t actor, Vec3& axisZ, Vec3* position = nullptr) {
    const uintptr_t physics = PhysicsObject(actor);
    if (!physics || !Read(physics + 0x80, axisZ) || !Finite(axisZ)) return false;
    if (position && (!Read(physics + 0x90, *position) || !Finite(*position))) return false;
    return true;
}

// Return an actor's yaw from the TransformSync rotation the game itself uses in the update, or kMissing.
float ReadSyncYaw(uintptr_t actor) {
    const uintptr_t components = ReadPtr(actor + 0x68);
    const uintptr_t sync = components ? ReadPtr(components + 0x1A0) : 0;
    float q[4];
    if (!sync || !SafeRead(sync + 0xFC, q, sizeof q)) return kMissing;
    const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!std::isfinite(n) || std::fabs(n - 1.0f) > 0.02f) return kMissing;
    return YawDeg(2 * (q[0] * q[2] + q[3] * q[1]), 1 - 2 * (q[0] * q[0] + q[1] * q[1]));
}

// Read an actor's current chart state pointer and that state's value, leaving value at kMissing if the state has none.
// Return false if the chain to the state can't be read.
bool ReadChartState(uintptr_t actor, uintptr_t& state, float& value) {
    state = 0;
    value = kMissing;
    const uintptr_t components = ReadPtr(actor + 0x68);
    const uintptr_t control = components ? ReadPtr(components + 0x40) : 0;
    const uintptr_t chartInfo = control ? ReadPtr(control + 0x30) : 0;
    uint8_t index = 0;
    if (!chartInfo || !Read(chartInfo + 0x1B, index)) return false;
    const uintptr_t chart = ReadPtr(control + static_cast<uintptr_t>(index) * 8 + 0x88);
    const uintptr_t runtime = chart ? ReadPtr(chart + 0x18) : 0;
    state = runtime ? ReadPtr(runtime + 0x28) : 0;
    if (!state) return false;
    uint8_t valueKind = 0;
    uint16_t valueOffset = 0;
    const uintptr_t values = ReadPtr(runtime + 0x38);
    if (values && Read(state + 0x7A, valueKind) && valueKind >= 1 && valueKind <= 32 && Read(state + 0x78, valueOffset)) {
        float v = 0;
        if (Read(values + valueOffset + 0x18, v) && std::isfinite(v)) value = v;
    }
    return true;
}

// Read the X and Z of an actor's velocity from its TransformSync object.
bool ReadVelocity(uintptr_t actor, float& x, float& z) {
    const uintptr_t components = ReadPtr(actor + 0x68);
    const uintptr_t sync = components ? ReadPtr(components + 0x1A0) : 0;
    return sync && Read(sync + 0x188, x) && Read(sync + 0x190, z) && std::isfinite(x) && std::isfinite(z);
}

// Resolve the controlled actor, its mount through the vehicle component link, and the mount's facing. The controlled
// actor is [[manager+0x58]+0xD8], which follows a switch to a follower, or [manager+0x50], which stays on Kliff, if it
// can't be read.
Ride ResolveRide() {
    Ride ride;
    const uintptr_t world = ReadPtr(g_base + g_worldSystemSlot);
    const uintptr_t manager = world ? ReadPtr(world + 0x30) : 0;
    if (!manager || !HasVtable(manager, g_vtActorManager)) return ride;
    const uintptr_t control = ReadPtr(manager + 0x58);
    ride.rider = control ? ReadPtr(control + 0xD8) : 0;
    if (!ride.rider) ride.rider = ReadPtr(manager + 0x50);
    if (!ride.rider) return ride;
    const uintptr_t components = ReadPtr(ride.rider + 0x68);
    const uintptr_t vehicle = components ? ReadPtr(components + 0x48) : 0;
    if (!vehicle || !HasVtable(vehicle, g_vtVehicleComponent)) return ride;
    const uintptr_t link = ReadPtr(vehicle + 0x18);
    int8_t seat = -1;
    if (!link || !Read(link + 0x10, ride.mountKey) || ride.mountKey == 0) return ride;
    if (!Read(link + 0x14, seat) || seat == -1) return ride;
    ride.mounted = true;
    ride.mount = FindActor(manager, ride.mountKey);
    if (ride.mount && ReadPhysics(ride.mount, ride.axisZ)) {
        ride.haveForward = true;
        ride.forwardFromMount = true;
    } else if (ReadPhysics(ride.rider, ride.axisZ)) {
        ride.haveForward = true;
    }
    return ride;
}

// Return the printable text at addr, up to 127 characters.
std::string ReadText(uintptr_t addr) {
    std::string text;
    for (int i = 0; i < 127; ++i) {
        char c = 0;
        if (!Read(addr + i, c) || c < 0x20 || c > 0x7E) break;
        text.push_back(c);
    }
    return text;
}

// Return the entry in g_groundMounts for a package name in any case, or nullptr.
const GroundMount* FindGroundMount(const std::string& name) {
    for (const GroundMount& mount : g_groundMounts) {
        if (_stricmp(name.c_str(), mount.package) == 0) return &mount;
    }
    return nullptr;
}

// Return a mount's action package name, which is the element name in characteractionpackagedescription.xml, in lowercase
// at +0x18. The name at +0x48 is only there on some mounts, so it's used if +0x18 isn't a ground mount.
std::string ReadPackageName(uintptr_t mount) {
    const uintptr_t components = ReadPtr(mount + 0x68);
    const uintptr_t control = components ? ReadPtr(components + 0x40) : 0;
    const uintptr_t owner = control ? ReadPtr(control + 0x28) : 0;
    const uintptr_t package = owner ? ReadPtr(owner + 0x18) : 0;
    if (!package) return {};
    const std::string lower = ReadText(package + 0x18);
    if (FindGroundMount(lower)) return lower;
    const std::string upper = ReadText(package + 0x48);
    return FindGroundMount(upper) ? upper : lower;
}

// Return a mount's appearance file path, which separates mounts that share a package, or nothing if it can't be read.
std::string ReadAppearance(uintptr_t mount) {
    const uintptr_t components = ReadPtr(mount + 0x68);
    const uintptr_t control = components ? ReadPtr(components + 0x40) : 0;
    const uintptr_t first = control ? ReadPtr(control + 0x40) : 0;
    const uintptr_t second = first ? ReadPtr(first + 0x38) : 0;
    return second ? ReadText(second + 0x18) : std::string();
}

// Key names accepted by Toggle and Reload under [Keys], besides F1 to F24, A to Z, 0 to 9 and Numpad0 to Numpad9.
constexpr struct {
    const wchar_t* name;
    int vk;
} kNamedKeys[] = {
    {L"Insert", VK_INSERT}, {L"Delete", VK_DELETE}, {L"Home", VK_HOME},           {L"End", VK_END},
    {L"PageUp", VK_PRIOR},  {L"PageDown", VK_NEXT}, {L"Pause", VK_PAUSE},         {L"ScrollLock", VK_SCROLL},
};

// Return the virtual-key code for a key name in any case, or 0 if it isn't an accepted name. W, A, S and D return 0,
// because they ride the mount.
int ParseKeyName(const std::wstring& name) {
    const auto digits = [](const wchar_t* p) {
        if (!*p) return false;
        for (; *p; ++p) {
            if (!iswdigit(*p)) return false;
        }
        return true;
    };
    if (name.size() == 1) {
        const wchar_t c = towupper(name[0]);
        if (c == L'W' || c == L'A' || c == L'S' || c == L'D') return 0;
        return (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ? c : 0;
    }
    if (towupper(name[0]) == L'F' && name.size() <= 3 && digits(name.c_str() + 1)) {
        const int n = _wtoi(name.c_str() + 1);
        return n >= 1 && n <= 24 ? VK_F1 + n - 1 : 0;
    }
    if (name.size() == 7 && _wcsnicmp(name.c_str(), L"Numpad", 6) == 0 && digits(name.c_str() + 6)) {
        return VK_NUMPAD0 + (name[6] - L'0');
    }
    for (const auto& key : kNamedKeys) {
        if (_wcsicmp(name.c_str(), key.name) == 0) return key.vk;
    }
    return 0;
}

// Replace the backward speeds, feature flags, key steering ramp, steering bias, reverse steering invert, stick deadzone,
// toggle key and reload key with any values in the ini at path, and log what's in use. A setting the ini lacks is reset
// to its default and written with it, so that an ini from an earlier version gains new settings.
void LoadSettings(const std::wstring& path) {
    wchar_t text[32];
    const auto readText = [&](const wchar_t* section, const wchar_t* key) {
        return GetPrivateProfileStringW(section, key, L"", text, 32, path.c_str()) != 0;
    };
    int added = 0;
    bool writeFailed = false;
    const auto addMissing = [&](const wchar_t* section, const wchar_t* key, const wchar_t* value) {
        if (WritePrivateProfileStringW(section, key, value, path.c_str())) {
            ++added;
        } else if (!writeFailed) {
            writeFailed = true;
            LogProblem("ini: couldn't add %ls=%ls under [%ls], error %lu", key, value, section, GetLastError());
        }
    };
    int found = 0;
    // Return the value at section and key clamped to low and high, or fallback, which is written, if the key is missing.
    const auto readFloat = [&](const wchar_t* section, const wchar_t* key, float low, float high,
                               const wchar_t* fallback) {
        if (readText(section, key)) {
            ++found;
            return std::clamp(wcstof(text, nullptr), low, high);
        }
        addMissing(section, key, fallback);
        return wcstof(fallback, nullptr);
    };
    const auto readFlag = [&](const wchar_t* section, const wchar_t* key, bool fallback) {
        if (readText(section, key)) {
            ++found;
            return wcstol(text, nullptr, 10) != 0;
        }
        addMissing(section, key, fallback ? L"1" : L"0");
        return fallback;
    };
    g_cameraDetached = readFlag(L"Features", L"CameraDetached", true);
    g_tapBrake = readFlag(L"Features", L"TapBrake", true);
    for (GroundMount& mount : g_groundMounts) {
        const std::string name(mount.package);
        const std::wstring key(name.begin(), name.end());
        wchar_t fallback[16];
        swprintf(fallback, 16, L"%.1f", mount.defaultBackwardSpeed);
        mount.backwardSpeed = readFloat(L"BackwardSpeed", key.c_str(), kBackwardSpeedMin, kBackwardSpeedMax, fallback);
    }
    g_backwardSteerInvert = readFlag(L"Reverse", L"InvertSteer", true);
    g_reverseDeadzone = readFloat(L"Reverse", L"StickDeadzone", 0.0f, 1.0f, L"0.30");
    g_keyRampMs = readFloat(L"Steering", L"KeyRampMs", 0.0f, kKeyRampMsMax, L"300");
    g_lowSpeed = readFloat(L"Steering", L"LowSpeed", 0.0f, kSteerSpeedMax, L"2.2");
    g_lowSpeedBias = readFloat(L"Steering", L"LowSpeedBias", 0.0f, 1.0f, L"0.89");
    g_highSpeed = readFloat(L"Steering", L"HighSpeed", 0.0f, kSteerSpeedMax, L"4.8");
    g_highSpeedBias = readFloat(L"Steering", L"HighSpeedBias", 0.0f, 1.0f, L"0.61");
    const auto readKey = [&](const wchar_t* key, const wchar_t* defaultName, int defaultVk, int& vk) {
        vk = defaultVk;
        std::wstring name = defaultName;
        if (!readText(L"Keys", key)) {
            addMissing(L"Keys", key, defaultName);
            return name;
        }
        ++found;
        if (const int parsed = ParseKeyName(text)) {
            vk = parsed;
            name = text;
        } else {
            LogProblem("ini: %ls=%ls isn't an accepted key, so %ls is used", key, text, defaultName);
        }
        return name;
    };
    const std::wstring toggleName = readKey(L"Toggle", L"F5", VK_F5, g_toggleKey);
    const std::wstring reloadName = readKey(L"Reload", L"End", VK_END, g_reloadKey);
    if (!readText(L"Debug", L"Logging")) addMissing(L"Debug", L"Logging", L"0");
    Log("ini: %d values read, %d added, camera detached %d, tap brake %d, key ramp %.0fms, steer bias %.2f at %.1f m/s "
        "to %.2f at %.1f m/s, invert %d, deadzone %.2f, toggle key %ls, reload key %ls",
        found, added, g_cameraDetached.load() ? 1 : 0, g_tapBrake.load() ? 1 : 0, g_keyRampMs.load(),
        g_lowSpeedBias.load(), g_lowSpeed.load(), g_highSpeedBias.load(), g_highSpeed.load(),
        g_backwardSteerInvert.load() ? 1 : 0, g_reverseDeadzone.load(), toggleName.c_str(), reloadName.c_str());
}

// Return whether the taming minigame's UI was updated within kRodeoTimeoutMs.
bool RodeoActive() {
    static std::atomic<uint64_t> lastCalls{0};
    static std::atomic<ULONGLONG> lastChange{0};
    if (!g_rodeoCalls) return false;
    const uint64_t calls = *g_rodeoCalls;
    const ULONGLONG now = GetTickCount64();
    if (calls != lastCalls.exchange(calls)) lastChange = now;
    return now - lastChange.load() < kRodeoTimeoutMs;
}

bool RidingGroundMount(const Ride& ride) {
    return g_enabled.load() && g_suspendCount.load() == 0 && ride.mounted && ride.mount != 0 &&
           ride.mount == g_groundMount.load() && !RodeoActive();
}

// Return how far key steering has ramped in, from 0 to 1, and set side to the side it steers, or 0 once it has ramped
// out. The ramp moves toward 1 over durationMs while stickX steers to side, and toward 0 over durationMs while stickX is
// centred. Steering to the other side restarts it from 0, and analog steering clears it and returns 1.
float UpdateSteerRamp(float stickX, bool digital, float durationMs, int& side) {
    const int input = stickX > 0.01f ? 1 : stickX < -0.01f ? -1 : 0;
    const ULONGLONG now = GetTickCount64();
    const float step =
        durationMs > 0.0f ? static_cast<float>(now - g_steerTick.exchange(now)) / durationMs : 1.0f;
    float ramp = g_steerRamp.load();
    side = g_steerSide.load();
    if (input != 0 && !digital) {
        side = 0;
        ramp = 0.0f;
    } else if (input != 0) {
        ramp = input == side ? std::min(ramp + step, 1.0f) : 0.0f;
        side = input;
    } else {
        ramp = std::max(ramp - step, 0.0f);
        if (ramp == 0.0f) side = 0;
    }
    g_steerSide = side;
    g_steerRamp = ramp;
    return input != 0 && !digital ? 1.0f : ramp;
}

// Return whether a raw stick reads like keys: each axis at 0 or full, or both axes equal and large, as on a diagonal.
bool DigitalStick(float x, float y) {
    const float ax = std::fabs(x), ay = std::fabs(y);
    const auto keyAxis = [](float v) { return v < 0.001f || v > 0.999f; };
    return (keyAxis(ax) && keyAxis(ay)) || (std::fabs(ax - ay) < 0.001f && ax > 0.7f);
}

// Log the raw stick each time steering input changes between digital and analog.
void LogStickKind(float x, float y, bool digital) {
    static std::atomic<int> last{-1};
    if (last.exchange(digital ? 1 : 0) != (digital ? 1 : 0)) {
        Log("stick input %s: %.3f, %.3f", digital ? "digital" : "analog", x, y);
    }
}

// Turn a forward stick vector further from straight ahead, keeping its magnitude, so that the mount turns tighter: the
// angle is multiplied by twice g_lowSpeedBias at g_lowSpeed and below, blending to twice g_highSpeedBias at g_highSpeed
// and above, capped at kMaxSteerAngle, then scaled by ramp. A ramp below 1 / (2 * bias) steers less than the unchanged
// stick.
void TightenSteering(float& x, float& y, float speed, float ramp) {
    const float low = g_lowSpeed.load(), span = g_highSpeed.load() - low;
    // A HighSpeed at or below LowSpeed switches between the biases at LowSpeed.
    const float t = span > 0.0f ? std::clamp((speed - low) / span, 0.0f, 1.0f) : speed > low ? 1.0f : 0.0f;
    const float lowBias = g_lowSpeedBias.load();
    const float factor = 2.0f * (lowBias + (g_highSpeedBias.load() - lowBias) * t);
    const float magnitude = std::hypot(x, y);
    const float angle = std::min(std::atan2(std::fabs(x), y) * factor, kMaxSteerAngle) * ramp;
    x = std::copysign(magnitude * std::sin(angle), x);
    y = magnitude * std::cos(angle);
}

// Replace the component's camera forward and right vectors with ones aligned to the mount, keeping their handedness.
bool ApplyMountDirection(uintptr_t input, const Ride& ride, InputSample& sample) {
    Vec3 forward, right;
    if (!Read(input + kInput_CameraForward, forward) || !Read(input + kInput_CameraRight, right)) return false;
    if (!Finite(forward) || !Finite(right)) return false;
    sample.cameraYaw = YawDeg(forward.x, forward.z);

    // The game's move angle orients the actor's +Z against the resolved direction, so forward is minus the Z axis.
    const float sign = -1.0f;
    const float len = std::hypot(ride.axisZ.x, ride.axisZ.z);
    if (len < 0.001f) return false;
    const float tx = sign * ride.axisZ.x / len, tz = sign * ride.axisZ.z / len;

    static float handedness = 1.0f;
    const float cross = forward.x * right.z - forward.z * right.x;
    if (std::fabs(cross) > 0.01f) handedness = cross > 0 ? 1.0f : -1.0f;
    const float rightLen = std::hypot(right.x, right.z);

    const Vec3 newForward{tx, 0.0f, tz};
    const Vec3 newRight{-tz * handedness * rightLen, right.y, tx * handedness * rightLen};
    sample.targetYaw = YawDeg(tx, tz);
    return SafeWrite(input + kInput_CameraForward, &newForward, sizeof newForward) &&
           SafeWrite(input + kInput_CameraRight, &newRight, sizeof newRight);
}

// Move the mount backward along its facing while g_backwardWanted is set, starting once it's below kBackwardMaxStartSpeed.
// The move goes through its physics position, so the game still applies ground height and collisions.
void UpdateBackwardWalk(const Ride& ride) {
    static bool active = false;
    static LARGE_INTEGER last{};

    const uintptr_t physics = PhysicsObject(ride.mount);
    Vec3 axisZ{}, position{};
    if (!g_backwardWanted.load() || !physics || !Read(physics + 0x80, axisZ) || !Read(physics + 0x90, position) ||
        !Finite(axisZ) || !Finite(position)) {
        active = false;
        g_backwardWalking = false;
        return;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    if (!active) {
        if (g_mountSpeed.load() >= kBackwardMaxStartSpeed) return;
        active = true;
        g_backwardWalking = true;
        last = now;
        return;
    }
    const float dt = std::min(static_cast<float>(now.QuadPart - last.QuadPart) / frequency.QuadPart, 0.1f);
    last = now;
    const float len = std::hypot(axisZ.x, axisZ.z);
    if (len < 0.001f) return;
    const float rate = g_backwardRate.load();
    position.x += axisZ.x / len * rate * dt;
    position.z += axisZ.z / len * rate * dt;
    SafeWrite(physics + 0x90, &position, sizeof position);
}

void OnInputUpdate(SafetyHookContext& ctx) {
    const uintptr_t input = ctx.rdi;
    uintptr_t actor = 0;
    Read(input + kInput_Actor, actor);
    const Ride ride = ResolveRide();

    InputSample& sample = g_samples[actor != 0 && actor == ride.rider ? 0 : 1];
    sample.actor = actor;
    float stick[2] = {}, angle = 0, relative = 0;
    SafeRead(input + kInput_Stick, stick, sizeof stick);
    Read(input + kInput_MoveAngle, angle);
    Read(input + kInput_MoveAngleRelative, relative);
    sample.stickX = stick[0];
    sample.stickY = stick[1];
    sample.angle = angle * kRadToDeg;
    sample.relative = relative * kRadToDeg;

    bool applied = false;
    const bool playerInput = actor != 0 && (actor == ride.rider || actor == ride.mount);
    if (playerInput && RidingGroundMount(ride) && ride.haveForward && g_cameraDetached.load()) {
        applied = ApplyMountDirection(input, ride, sample);
    }
    sample.applied = applied;
    if (RidingGroundMount(ride) && actor == ride.mount) {
        UpdateBackwardWalk(ride);
    }
}

// Return whether backward input should read as forward for now: for kBackwardPulseMs once the mount is below
// kBackwardMaxStartSpeed, once per press.
bool UpdateBackwardPulse(bool wanted) {
    static std::atomic<bool> pulsed{false};
    g_backwardWanted = wanted;
    const ULONGLONG now = GetTickCount64();
    if (!wanted) {
        pulsed = false;
        g_backwardPulseEnd = 0;
        return false;
    }
    if (g_mountSpeed.load() < kBackwardMaxStartSpeed && !pulsed.exchange(true)) {
        g_backwardPulseEnd = now + kBackwardPulseMs;
    }
    return now < g_backwardPulseEnd.load();
}

// Start another backward pulse if the mount has left its walk while the walk is running, so that the walking animation
// returns. On any mount, a chart state with no value means a stop or idle. The horse's kStateWalk checks also catch states
// that have a value. Wait for steering to end, because steering with a pulse is a forward turn.
void UpdateBackwardRecovery(const Ride& ride, bool steering) {
    static bool inWalk = false;
    static ULONGLONG nextAllowed = 0, lostSince = 0, nextLostPulse = 0;
    if (!g_backwardWanted.load() || !g_backwardWalking.load()) {
        inWalk = false;
        lostSince = 0;
        return;
    }
    uintptr_t state = 0;
    float value = 0;
    if (!ReadChartState(ride.mount, state, value)) return;
    const auto id = static_cast<uint16_t>(state);
    const ULONGLONG now = GetTickCount64();
    if (value == kMissing && !steering && g_mountSpeed.load() > kBackwardLostMinSpeed) {
        if (lostSince == 0) lostSince = now;
        if (now - lostSince >= kBackwardLostDelayMs && now >= nextLostPulse) {
            nextLostPulse = now + kBackwardLostGapMs;
            g_backwardPulseEnd = now + kBackwardPulseMs;
            Log("backward lost pulse from state %04X tick=%llu speed=%.2f", id, now, g_mountSpeed.load());
        }
        return;
    }
    lostSince = 0;
    if (id == kStateWalk || id == kStateWalkSteer) {
        inWalk = true;
        return;
    }
    if (!inWalk || id == kStateWalkStart || steering || now < nextAllowed ||
        g_mountSpeed.load() <= kBackwardLostMinSpeed) {
        return;
    }
    nextAllowed = now + kBackwardRecoveryGapMs;
    g_backwardPulseEnd = now + kBackwardPulseMs;
    Log("backward recovery pulse from state %04X at speed %.2f", id, g_mountSpeed.load());
}

// Set g_braking from backward input on a g_brakeMount, and log when it changes.
void UpdateBraking(bool braking) {
    if (g_braking.exchange(braking) != braking) Log("brake reverse %s", braking ? "on" : "off");
}

// Return whether the game's brake key is held, asking the same input object as the chart key condition, so that
// rebinding and gamepads count. Return false if g_keyCheck wasn't found or the object isn't available.
bool BrakeKeyHeld() {
    if (!g_keyCheck) return false;
    const uintptr_t world = ReadPtr(g_base + g_worldSystemSlot);
    const uintptr_t system = world ? ReadPtr(world + 0xD8) : 0;
    const uintptr_t list = system ? ReadPtr(system + 0x20) : 0;
    uint32_t count = 0;
    if (!list || !Read(list + 0x28, count) || count == 0) return false;
    const uintptr_t first = ReadPtr(list + 0x20);
    const uintptr_t input = first ? ReadPtr(first + 0x10) : 0;
    const uintptr_t vtable = input ? ReadPtr(input) : 0;
    const uintptr_t query = vtable ? ReadPtr(vtable + kKeyQuerySlot * sizeof(uintptr_t)) : 0;
    if (!query) return false;
    __try {
        return reinterpret_cast<bool (*)(uintptr_t, uint32_t)>(query)(input, kKeyBrakeHash);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Return whether a slowdown or step down is running. Either starts when S is pressed with W held, the brake key is
// pressed with forward true, or backward becomes true, while the mount is at kBrakeGapMinSpeed or above in a chart state
// with a value above 0.
//
// On g_stepDownMount, a step down sets g_stepDown, so that the chart reads T66 and moves down one gait. It ends when the
// chart state changes or the mount is below kBrakeGapStopSpeed. If the state hasn't changed kStepDownWaitMs after the
// state's first kStepDownStateMs, there's no gait below, and a slowdown starts instead. Once the input that started a
// step down has been held for kHoldBrakeMs, the next step down starts without a press, so that a hold steps down to a stop.
//
// A slowdown sets g_brakeGap, so that the chart reads no move input. It ends on the second consecutive change into a
// chart state whose value is 0 or missing, below kBrakeGapStopSpeed, on steering, or after kBrakeGapMaxMs. A slowdown on
// g_brakeMount that started above kBrakeMountLowValue also ends on the first such change once speed is below
// kBrakeMountEndSpeed, so that a tap at cruise doesn't run on to the time cap.
bool UpdateBrakeGap(const Ride& ride, bool steering, bool backward, bool forward) {
    static bool sWas = false, backwardWas = false, brakeWas = false;
    static uintptr_t lastState = 0;
    static int slowingStates = 0;
    static ULONGLONG start = 0;
    static float startValue = 0.0f;

    const bool s = GameFocused() && KeyDown('S');
    const bool brake = BrakeKeyHeld();
    const bool brakePressed = brake && !brakeWas;
    const bool sPressed = s && !sWas && KeyDown('W');
    const bool backwardPressed = backward && !backwardWas;
    const bool pressed = sPressed || backwardPressed || (brakePressed && forward);
    const bool held = (s && KeyDown('W')) || backward || (brake && forward);
    // Whether the input that started a step down is still held, so that the next gait's step down starts without a press.
    static bool holdChain = false;
    static ULONGLONG holdSince = 0;
    if (!held) holdChain = false;
    brakeWas = brake;
    sWas = s;
    backwardWas = backward;
    uintptr_t state = 0;
    float value = kMissing;
    const bool haveState = ReadChartState(ride.mount, state, value);
    const ULONGLONG now = GetTickCount64();
    const float speed = g_mountSpeed.load();
    if (brakePressed) {
        Log("brake key press tick=%llu forward=%d steering=%d speed=%.2f value=%.3f", now, forward ? 1 : 0,
            steering ? 1 : 0, speed, value);
    }
    // When the chart entered its current state, for the step down's TBA(0.5,4) wait.
    static uintptr_t seenState = 0;
    static ULONGLONG stateSince = 0;
    static ULONGLONG stepDeadline = 0;
    if (haveState && state != seenState) {
        seenState = state;
        stateSince = now;
    }
    // W with S, or a stick pulled back, reads as no move input, which would send the chart into its slowing node after a
    // step down. g_holdInput keeps it reading input until that's released, or for kHoldInputMs after the step ends.
    static ULONGLONG holdCap = 0;
    if (g_holdInput.load()) {
        const char* reason = !s && !backward                ? "released"
                             : holdCap && now >= holdCap    ? "held"
                                                            : nullptr;
        if (reason) {
            g_holdInput = false;
            Log("hold input end tick=%llu speed=%.2f reason=%s", now, speed, reason);
        }
    }
    const auto startSlowdown = [&](const char* source) {
        g_brakeGap = true;
        startValue = value;
        lastState = state;
        slowingStates = 0;
        start = now;
        Log("brake gap start tick=%llu speed=%.2f value=%.3f state=%04X shift=%d source=%s", now, speed, value,
            static_cast<uint16_t>(state), KeyDown(VK_SHIFT) ? 1 : 0, source);
    };
    if (g_stepDown.load()) {
        const char* reason = haveState && state != lastState ? "gait changed"
                             : speed < kBrakeGapStopSpeed    ? "stopped"
                             : now >= stepDeadline           ? "no step"
                                                             : nullptr;
        if (!reason) return true;
        g_stepDown = false;
        Log("step down end tick=%llu after=%llums speed=%.2f state=%04X value=%.3f reason=%s", now, now - start, speed,
            static_cast<uint16_t>(state), value, reason);
        holdCap = now + kHoldInputMs;
        if (strcmp(reason, "no step") != 0) return false;
        // No gait below this one, so slow the mount instead.
        g_holdInput = false;
        holdChain = false;
        startSlowdown("no step");
        return true;
    }
    if (!g_brakeGap.load()) {
        const bool chained = !pressed && holdChain && now - holdSince >= kHoldBrakeMs;
        if (!(pressed || chained) || steering || speed < kBrakeGapMinSpeed || !haveState || value <= 0.0f ||
            g_backwardWalking.load()) {
            return false;
        }
        const char* source = chained ? "hold" : sPressed ? "S" : backwardPressed ? "stick" : "brake key";
        if (ride.mount == g_stepDownMount.load() && g_cachedConditionRead) {
            g_stepDown = true;
            if (!chained) holdSince = now;
            holdChain = true;
            if (sPressed || backwardPressed || (chained && (s || backward))) {
                g_holdInput = true;
                holdCap = 0;
            }
            lastState = state;
            start = now;
            stepDeadline = std::max(now, stateSince + kStepDownStateMs) + kStepDownWaitMs;
            Log("step down start tick=%llu speed=%.2f value=%.3f state=%04X in state %llums shift=%d source=%s", now,
                speed, value, static_cast<uint16_t>(state), now - stateSince, KeyDown(VK_SHIFT) ? 1 : 0, source);
            return true;
        }
        startSlowdown(source);
        return true;
    }
    if (haveState && state != lastState) {
        lastState = state;
        slowingStates = value == 0.0f || value == kMissing ? slowingStates + 1 : 0;
    }
    const bool brakeMountDropped = ride.mount == g_brakeMount.load() && startValue > kBrakeMountLowValue &&
                                   slowingStates >= 1 && speed < kBrakeMountEndSpeed;
    const char* reason = slowingStates >= 2           ? "next state"
                         : brakeMountDropped          ? "end speed"
                         : speed < kBrakeGapStopSpeed ? "stopped"
                         : steering                   ? "steering"
                                                      : nullptr;
    if (!reason && now - start >= kBrakeGapMaxMs) reason = "time cap";
    if (!reason) return true;
    g_brakeGap = false;
    Log("brake gap end tick=%llu after=%llums speed=%.2f reason=%s", now, now - start, speed, reason);
    return false;
}

// Run UpdateBrakeGap for the mount's input only, one call at a time, because OnStickRead runs on more than one game
// thread. Other calls return whether a slowdown or step down is running, without waiting.
bool RunBrakeGap(const Ride& ride, uintptr_t inputActor, bool steering, bool backward, bool forward) {
    static SRWLOCK lock = SRWLOCK_INIT;
    if (inputActor != ride.mount || !TryAcquireSRWLockExclusive(&lock)) return g_brakeGap.load() || g_stepDown.load();
    const bool running = UpdateBrakeGap(ride, steering, backward, forward);
    ReleaseSRWLockExclusive(&lock);
    return running;
}

// Adjust the player's or their mount's raw stick before the update reads it: clear backward input, leaving the backward walk to the position write,
// and tighten forward steering. S alone starts the backward walk, and A or D during it steers. On g_brakeMount, S brakes
// instead, which the chart takes as reverse, and A or D pass through as they do with the brake key. In both reverses,
// g_backwardSteerInvert swaps A and D. Forward steering ramps in over g_keyRampMs, or at least kStandingRampMs from
// standing, and back out over the same time after A or D is released, only for digital input, as an analog stick
// already moves gradually. During a UpdateBrakeGap slowdown, the
// stick is zeroed only if OnCachedCondition isn't installed to answer T10, and with g_cameraDetached off that's the only
// edit.
void OnStickRead(SafetyHookContext& ctx) {
    const Ride ride = ResolveRide();
    if (!RidingGroundMount(ride)) {
        g_backwardWanted = false;
        g_backwardWalking = false;
        UpdateBraking(false);
        g_brakeGap = false;
        g_stepDown = false;
        g_holdInput = false;
        return;
    }
    uintptr_t inputActor = 0;
    if (!Read(ctx.rdi + kInput_Actor, inputActor) || (inputActor != ride.rider && inputActor != ride.mount)) return;
    float velX = 0, velZ = 0;
    if (ReadVelocity(ride.mount, velX, velZ)) g_mountSpeed = std::hypot(velX, velZ);
    float stick[2];
    if (!SafeRead(ctx.rdi + kInput_RawStick, stick, sizeof stick)) return;
    if (inputActor == ride.mount) {
        g_rawStickX = stick[0];
        g_rawStickY = stick[1];
        g_mountInput = ctx.rdi;
    }
    if (!g_tapBrake.load()) {
        g_brakeGap = false;
        g_stepDown = false;
        g_holdInput = false;
    }
    if (!g_cameraDetached.load()) {
        UpdateBackwardPulse(false);
        UpdateBraking(false);
        // The stick's direction is relative to the camera here, so it says nothing about steering or backward input.
        if (g_tapBrake.load() && RunBrakeGap(ride, inputActor, false, false, std::hypot(stick[0], stick[1]) > 0.01f)) {
            if (!g_cachedConditionRead) {
                stick[0] = stick[1] = 0.0f;
                SafeWrite(ctx.rdi + kInput_RawStick, stick, sizeof stick);
            }
        }
        return;
    }
    const bool digital = DigitalStick(stick[0], stick[1]);
    if (stick[1] < 0.0f && !digital &&
        std::atan2(std::fabs(stick[0]), -stick[1]) <= g_reverseDeadzone.load() * kHalfPi) {
        stick[0] = 0.0f;
    }
    const float speed = g_mountSpeed.load();
    const float rampMs =
        speed < kStandingSpeed ? std::max(g_keyRampMs.load(), kStandingRampMs) : g_keyRampMs.load();
    int rampSide = 0;
    const float ramp = UpdateSteerRamp(stick[0], digital, rampMs, rampSide);
    const bool backward = stick[1] < kBackwardStickY;
    const bool steering = std::fabs(stick[0]) > 0.01f;
    if (steering) LogStickKind(stick[0], stick[1], digital);
    const bool brakeMount = ride.mount == g_brakeMount.load();
    UpdateBraking(brakeMount && backward);
    if (brakeMount && backward) {
        UpdateBackwardPulse(false);
        if (g_backwardSteerInvert.load()) stick[0] = -stick[0];
        stick[1] = 0.0f;
        SafeWrite(ctx.rdi + kInput_RawStick, stick, sizeof stick);
        return;
    }
    // Answering T10 leaves the stick as is, so steering can carry on through the slowdown instead of blocking or ending it.
    const bool answerNoInput = g_cachedConditionRead != nullptr;
    const bool gap = g_tapBrake.load() && RunBrakeGap(ride, inputActor,
                                                      !answerNoInput && std::fabs(stick[0]) > kBrakeGapSteerX, backward,
                                                      stick[1] > 0.0f);
    if (gap && !answerNoInput) {
        UpdateBackwardPulse(false);
        stick[0] = stick[1] = 0.0f;
        SafeWrite(ctx.rdi + kInput_RawStick, stick, sizeof stick);
        return;
    }
    const bool backwardWalk = backward && !gap;
    const bool reverseSteering = backwardWalk && steering && g_backwardWalking.load();
    const bool pulse = UpdateBackwardPulse(backwardWalk && (!steering || reverseSteering));
    UpdateBackwardRecovery(ride, steering);
    if (backwardWalk) {
        if (reverseSteering) {
            // Scale by the stick's sideways push relative to its backward push, which is 1 for keys and diagonals.
            const float share = std::fabs(stick[0]) / std::max(std::fabs(stick[0]), std::fabs(stick[1]));
            stick[0] = std::copysign(kBackwardSteer * share, stick[0]);
            if (g_backwardSteerInvert.load()) stick[0] = -stick[0];
        }
        stick[1] = pulse ? 1.0f : 0.0f;
    } else if (stick[1] < 0.0f) {
        stick[1] = 0.0f;
    } else if (stick[1] > 0.0f && (steering || (digital && rampSide != 0))) {
        if (!steering) {
            // Steer to the released key's side at the 45 degrees that W with A or D reads as, keeping the magnitude.
            constexpr float kDiagonal = 0.70710678f;
            stick[0] = static_cast<float>(rampSide) * stick[1] * kDiagonal;
            stick[1] *= kDiagonal;
        }
        TightenSteering(stick[0], stick[1], speed, ramp);
    } else {
        return;
    }
    SafeWrite(ctx.rdi + kInput_RawStick, stick, sizeof stick);
}

// Replace the rodeo UI's per-frame vtable slot with a stub that counts the call and jumps to the original, leaving every
// register except the flags untouched, so that RodeoActive can tell when the minigame is open. Return whether it installed.
bool InstallRodeoSwitch() {
    const auto vtable = reinterpret_cast<uintptr_t*>(g_base + g_vtRodeoUi);
    auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) {
        LogProblem("rodeo switch: stub allocation failed, so the mod won't pause for the taming minigame");
        return false;
    }
    // lock inc qword ptr [rip+8]; jmp qword ptr [rip+10]; the counter is at +16 and the original address at +24.
    const uint8_t code[] = {0xF0, 0x48, 0xFF, 0x05, 8, 0, 0, 0, 0xFF, 0x25, 10, 0, 0, 0};
    memcpy(stub, code, sizeof code);
    memcpy(stub + 24, &vtable[kRodeoUiFrameSlot], sizeof(uintptr_t));
    FlushInstructionCache(GetCurrentProcess(), stub, 32);
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[kRodeoUiFrameSlot], sizeof(uintptr_t), PAGE_READWRITE, &oldProtect)) {
        LogProblem("rodeo switch: vtable protection failed, so the mod won't pause for the taming minigame");
        return false;
    }
    g_rodeoCalls = reinterpret_cast<volatile uint64_t*>(stub + 16);
    vtable[kRodeoUiFrameSlot] = reinterpret_cast<uintptr_t>(stub);
    VirtualProtect(&vtable[kRodeoUiFrameSlot], sizeof(uintptr_t), oldProtect, &oldProtect);
    Log("rodeo switch installed");
    return true;
}

// Log the key check's first bytes if they differ from the file's, which means something patched it at runtime.
void LogKeyCheckBytes() {
    const auto* live = reinterpret_cast<const uint8_t*>(g_base + g_keyCheck);
    if (memcmp(live, kKeyCheckBytes, sizeof kKeyCheckBytes) == 0) {
        Log("key check bytes match the file");
        return;
    }
    char text[3 * 32 + 1] = {};
    for (int i = 0; i < 32; ++i) snprintf(text + i * 3, 4, "%02X ", live[i]);
    Log("key check bytes differ: %s", text);
    if (live[0] == 0xE9) {
        int32_t offset = 0;
        memcpy(&offset, live + 1, sizeof offset);
        const uintptr_t target = g_base + g_keyCheck + 5 + offset;
        HMODULE owner = nullptr;
        wchar_t path[MAX_PATH] = L"unknown";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(target), &owner)) {
            GetModuleFileNameW(owner, path, MAX_PATH);
        }
        Log("key check jumps to %p in %ls", reinterpret_cast<void*>(target), path);
    }
}

// Answer g_brakeMount's key_brake condition as held while g_braking is set, and otherwise return the game's answer.
uint8_t OnKeyCondition(uintptr_t context, uintptr_t* condition, void* a3, void* a4, uint8_t a5, void* a6, void* a7) {
    const uint8_t result = g_keyCondition(context, condition, a3, a4, a5, a6, a7);
    if (!g_braking.load()) return result;
    uintptr_t conditionData = 0;
    uint32_t hash = 0;
    if (!Read(reinterpret_cast<uintptr_t>(condition), conditionData) || !Read(conditionData + 8, hash) ||
        hash != kKeyBrakeHash) {
        return result;
    }
    uintptr_t actor = 0;
    Read(context + 8, actor);
    // Log the first few actors that read key_brake while braking, to show which chart takes the brake.
    static std::atomic<uintptr_t> logged[4];
    static std::atomic<int> loggedCount{0};
    if (g_logging && loggedCount.load() < 4 &&
        std::none_of(logged, logged + 4, [actor](const auto& seen) { return seen.load() == actor; })) {
        logged[loggedCount.fetch_add(1) & 3] = actor;
        Log("key_brake read for actor %p, brake mount %p, game answers %d", reinterpret_cast<void*>(actor),
            reinterpret_cast<void*>(g_brakeMount.load()), result);
    }
    return actor != 0 && actor == g_brakeMount.load() ? kConditionHolds : result;
}

// Return the chart condition handler table, or null if the getter fails.
uintptr_t* FindConditionTable() {
    __try {
        int32_t offset = 0;
        memcpy(&offset, reinterpret_cast<const void*>(g_base + g_conditionTableCall + 1), sizeof offset);
        const auto getTable = reinterpret_cast<uintptr_t* (*)()>(g_base + g_conditionTableCall + 5 + offset);
        return getTable();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// Return the key condition's slot in the chart condition handler table, or null if it doesn't hold g_keyCheck.
uintptr_t* FindKeyConditionSlot() {
    uintptr_t* table = FindConditionTable();
    return table && table[kKeyConditionSlot] == g_base + g_keyCheck ? &table[kKeyConditionSlot] : nullptr;
}

// Replace the key condition's handler table slot with OnKeyCondition, which calls the original, so that another mod's
// hook on the handler itself still runs. Without it, S uses the backward walk on every mount.
void InstallBrakeKey() {
    uintptr_t* slot = g_keyCheck && g_conditionTableCall ? FindKeyConditionSlot() : nullptr;
    if (!slot) {
        LogProblem("brake key: condition table not found, so S uses the backward walk on every mount");
        return;
    }
    DWORD oldProtect = 0;
    if (!VirtualProtect(slot, sizeof(uintptr_t), PAGE_READWRITE, &oldProtect)) {
        LogProblem("brake key: table protection failed, so S uses the backward walk on every mount");
        return;
    }
    g_keyCondition = reinterpret_cast<ConditionHandler>(*slot);
    *slot = reinterpret_cast<uintptr_t>(&OnKeyCondition);
    VirtualProtect(slot, sizeof(uintptr_t), oldProtect, &oldProtect);
    Log("brake key installed at table slot %p", static_cast<void*>(slot));
}

// Return the game's cached result for a chart condition type below kFirstTableCondition, with the ground mount's
// answers changed: while g_brakeGap is set it reads T10 as holding and TE as not, so that the chart sees no move input,
// while g_stepDown is set it reads T66 as holding, and while g_holdInput is set it reads move input. With logging, for
// the ground mount, log the first read of each type after each mount or remount, and each change of T10 with the game's
// answer and the raw stick before and after OnStickRead's edit.
uint8_t OnCachedCondition(uintptr_t component, uint32_t type, uint8_t a3, void* a4) {
    const uint8_t gameResult = g_cachedConditionRead(component, type, a3, a4);
    const uintptr_t mount = g_groundMount.load();
    uintptr_t actor = 0;
    if (mount == 0 || type >= kFirstTableCondition || !Read(component + 8, actor) || actor != mount) return gameResult;
    uint8_t result = gameResult;
    if (g_brakeGap.load()) {
        if (type == kConditionNoInput) result = kConditionHolds;
        if (type == kConditionMoveInput) result = kConditionFails;
    }
    if (g_stepDown.load() && type == kConditionStepDown) result = kConditionHolds;
    if (g_holdInput.load()) {
        if (type == kConditionNoInput) result = kConditionFails;
        if (type == kConditionMoveInput) result = kConditionHolds;
    }
    if (!g_logging) return result;
    static std::atomic<uint64_t> seen[3];
    if (g_conditionLogMount.exchange(mount) != mount) {
        for (auto& bits : seen) bits = 0;
        g_mountNoInput = -1;
    }
    const uint64_t bit = 1ull << (type % 64);
    if ((seen[type / 64].fetch_or(bit) & bit) == 0) {
        Log("mount condition 0x%02X first read: %d", type, result);
    }
    if (type == kConditionNoInput && g_mountNoInput.exchange(result) != result) {
        float sent[2] = {kMissing, kMissing};
        const uintptr_t input = g_mountInput.load();
        if (input) SafeRead(input + kInput_RawStick, sent, sizeof sent);
        Log("T10 %d game %d tick=%llu raw stick %.3f, %.3f sent %.3f, %.3f", result, gameResult, GetTickCount64(),
            g_rawStickX.load(), g_rawStickY.load(), sent[0], sent[1]);
    }
    return result;
}

// Replace the cached condition slot of ClientCharacterControlActorComponent's vtable with OnCachedCondition. Without it,
// a slowdown zeroes the stick instead, so steering blocks it.
void InstallNoInputAnswer() {
    if (!g_cachedConditionSlot) return;
    DWORD oldProtect = 0;
    if (!VirtualProtect(g_cachedConditionSlot, sizeof(uintptr_t), PAGE_READWRITE, &oldProtect)) {
        LogProblem("no input answer: vtable protection failed, so the slowdown doesn't start while steering");
        return;
    }
    g_cachedConditionRead = reinterpret_cast<CachedConditionRead>(*g_cachedConditionSlot);
    *g_cachedConditionSlot = reinterpret_cast<uintptr_t>(&OnCachedCondition);
    VirtualProtect(g_cachedConditionSlot, sizeof(uintptr_t), oldProtect, &oldProtect);
    Log("no input answer installed at vtable slot %p", static_cast<void*>(g_cachedConditionSlot));
}

bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool GameFocused() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Log the ground mount's chart state when it changes, because the CSV's 10 rows a second can miss short states.
void LogStateChange() {
    static uint16_t last = 0;
    const uintptr_t mount = g_groundMount.load();
    uintptr_t state = 0;
    float value = 0;
    if (!mount || !ReadChartState(mount, state, value)) {
        last = 0;
        return;
    }
    const auto id = static_cast<uint16_t>(state);
    if (id == last) return;
    last = id;
    float x = 0, z = 0;
    const bool haveVelocity = ReadVelocity(mount, x, z);
    Log("state %04X tick=%llu speed=%.2f", id, GetTickCount64(), haveVelocity ? std::hypot(x, z) : kMissing);
}

void WriteTelemetry(const Ride& ride, const std::string& package) {
    static Vec3 lastPos{};
    static ULONGLONG lastTick = 0, lastFlush = 0;
    static size_t rows = 0;
    if (!g_csv || rows > 500000) return;

    Vec3 riderAxis{}, riderPos{}, mountAxis{};
    const bool haveRider = ride.rider && ReadPhysics(ride.rider, riderAxis, &riderPos);
    const bool haveMount = ride.mount && ReadPhysics(ride.mount, mountAxis);

    const ULONGLONG now = GetTickCount64();
    float speed = kMissing, travelYaw = kMissing;
    if (haveRider && lastTick != 0 && now > lastTick) {
        const float dt = static_cast<float>(now - lastTick) / 1000.0f;
        const float dx = riderPos.x - lastPos.x, dz = riderPos.z - lastPos.z;
        speed = std::hypot(dx, dz) / dt;
        if (speed > 0.1f) travelYaw = YawDeg(dx, dz);
    }
    if (haveRider) {
        lastPos = riderPos;
        lastTick = now;
    }

    fprintf(g_csv, "%llu,%d,%d,%d,%d,%d,%d,%08X,%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", now, KeyDown('W') ? 1 : 0,
            KeyDown('A') ? 1 : 0, KeyDown('S') ? 1 : 0, KeyDown('D') ? 1 : 0, g_enabled.load() ? 1 : 0,
            ride.mounted ? 1 : 0, ride.mountKey, ride.forwardFromMount ? 1 : 0,
            haveRider ? YawDeg(riderAxis.x, riderAxis.z) : kMissing, haveMount ? YawDeg(mountAxis.x, mountAxis.z) : kMissing,
            ride.rider ? ReadSyncYaw(ride.rider) : kMissing, ride.mount ? ReadSyncYaw(ride.mount) : kMissing, speed,
            travelYaw);
    for (const InputSample& s : g_samples) {
        fprintf(g_csv, ",%d,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f", s.applied.load() ? 1 : 0, s.stickX.load(), s.stickY.load(),
                s.angle.load(), s.relative.load(), s.cameraYaw.load(), s.targetYaw.load());
    }
    uintptr_t chartState = 0;
    float chartValue = kMissing, velX = kMissing, velZ = kMissing;
    if (ride.mount) ReadChartState(ride.mount, chartState, chartValue);
    const bool haveVelocity = ride.mount && ReadVelocity(ride.mount, velX, velZ);
    fprintf(g_csv, ",%llX,%.3f,%.3f,%.3f,%.3f,%.2f", static_cast<unsigned long long>(chartState), chartValue,
            haveVelocity ? velX : kMissing, haveVelocity ? velZ : kMissing,
            haveVelocity ? std::hypot(velX, velZ) : kMissing, haveRider ? riderPos.y : kMissing);
    fprintf(g_csv, ",%s,%.2f,%.3f,%.3f,%d,%d,%d\n", package.c_str(), g_backwardRate.load(), g_rawStickX.load(),
            g_rawStickY.load(), KeyDown(VK_SHIFT) ? 1 : 0, g_brakeGap.load() ? 1 : 0, g_mountNoInput.load());
    ++rows;
    if (now - lastFlush > 1000) {
        fflush(g_csv);
        lastFlush = now;
    }
}

// Return whether this process is the game, because the ASI loader also loads this module into crashpad_handler.exe.
bool IsGameProcess() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* slash = wcsrchr(path, L'\\');
    return _wcsicmp(slash ? slash + 1 : path, L"CrimsonDesert.exe") == 0;
}

std::wstring ModuleDir(HMODULE module) {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    std::wstring dir(path);
    const size_t slash = dir.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : dir.substr(0, slash);
}

const IMAGE_NT_HEADERS* GameHeaders() {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    return reinterpret_cast<const IMAGE_NT_HEADERS*>(g_base + dos->e_lfanew);
}

// Which of the game's sections to scan. Section names change between builds, so these go by the section's flags.
enum class SectionKind { Code, Data, ReadOnlyData };

bool SectionIs(const IMAGE_SECTION_HEADER& section, SectionKind kind) {
    const bool exec = (section.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0;
    const bool write = (section.Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
    switch (kind) {
        case SectionKind::Code: return exec;
        case SectionKind::Data: return !exec;
        case SectionKind::ReadOnlyData: return !exec && !write;
    }
    return false;
}

struct Range {
    const uint8_t* first = nullptr;
    const uint8_t* last = nullptr;
};

constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;

// Return the readable parts of the game's sections of the given kind, joining adjacent regions so that a match can span
// them.
std::vector<Range> ReadableRanges(SectionKind kind) {
    std::vector<Range> ranges;
    const IMAGE_NT_HEADERS* nt = GameHeaders();
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (!SectionIs(*section, kind)) continue;
        const auto* p = reinterpret_cast<const uint8_t*>(g_base + section->VirtualAddress);
        const uint8_t* const end = p + section->Misc.VirtualSize;
        while (p < end) {
            MEMORY_BASIC_INFORMATION info;
            if (!VirtualQuery(p, &info, sizeof info)) break;
            const uint8_t* const regionEnd =
                std::min(static_cast<const uint8_t*>(info.BaseAddress) + info.RegionSize, end);
            if (info.State == MEM_COMMIT && (info.Protect & kReadable) && !(info.Protect & PAGE_GUARD)) {
                if (!ranges.empty() && ranges.back().last == p) {
                    ranges.back().last = regionEnd;
                } else {
                    ranges.push_back({p, regionEnd});
                }
            }
            p = regionEnd;
        }
    }
    return ranges;
}

// Bytes to search for. literal[i] is 0 where bytes[i] can be anything.
struct Pattern {
    std::vector<uint8_t> bytes;
    std::vector<uint8_t> literal;
};

Pattern ParseSignature(const char* text) {
    Pattern pattern;
    for (const char* p = text; *p;) {
        if (*p == ' ') {
            ++p;
            continue;
        }
        const bool wildcard = *p == '?';
        pattern.bytes.push_back(wildcard ? 0 : static_cast<uint8_t>(strtoul(std::string(p, 2).c_str(), nullptr, 16)));
        pattern.literal.push_back(wildcard ? 0 : 1);
        p += 2;
    }
    return pattern;
}

Pattern LiteralPattern(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    return {std::vector<uint8_t>(bytes, bytes + size), std::vector<uint8_t>(size, 1)};
}

// Append the address of every match in range to hits, and return false if reading faults.
bool ScanRange(const Range& range, const Pattern& pattern, std::vector<uintptr_t>& hits) {
    const size_t size = pattern.bytes.size();
    if (static_cast<size_t>(range.last - range.first) < size) return true;
    const uint8_t* const last = range.last - size;
    const uint8_t first = pattern.bytes[0];
    __try {
        for (const uint8_t* p = range.first; p <= last; ++p) {
            p = static_cast<const uint8_t*>(memchr(p, first, static_cast<size_t>(last - p) + 1));
            if (!p) break;
            size_t i = 1;
            while (i < size && (!pattern.literal[i] || p[i] == pattern.bytes[i])) ++i;
            if (i == size) hits.push_back(reinterpret_cast<uintptr_t>(p));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// Return the offset from g_base of every match in the game's sections of the given kind, or nothing if reading faults.
std::vector<uintptr_t> FindAll(const Pattern& pattern, SectionKind kind) {
    std::vector<uintptr_t> hits;
    for (const Range& range : ReadableRanges(kind)) {
        if (!ScanRange(range, pattern, hits)) {
            LogProblem("lookup scan: read fault in %p to %p", range.first, range.last);
            return {};
        }
    }
    for (uintptr_t& hit : hits) hit -= g_base;
    return hits;
}

// Return the offsets of the vtables for the primary base of the class with this RTTI name.
std::vector<uintptr_t> FindVtables(const char* className) {
    std::vector<uintptr_t> vtables;
    const std::vector<uintptr_t> names = FindAll(LiteralPattern(className, strlen(className) + 1), SectionKind::Data);
    if (names.empty()) return vtables;
    const auto descriptor = static_cast<uint32_t>(names[0] - 0x10);
    for (const uintptr_t field : FindAll(LiteralPattern(&descriptor, sizeof descriptor), SectionKind::ReadOnlyData)) {
        // A CompleteObjectLocator has signature 1 at +0, offset 0 at +4 for the primary base, the type descriptor at +12
        // and its own offset at +20. A vtable's entry -1 points to it.
        const uintptr_t locator = field - 12;
        uint32_t signature = 0, offset = 1, self = 0;
        if (!Read(g_base + locator, signature) || !Read(g_base + locator + 4, offset) ||
            !Read(g_base + locator + 20, self) || signature != 1 || offset != 0 || self != locator) {
            continue;
        }
        const uintptr_t pointer = g_base + locator;
        for (const uintptr_t hit : FindAll(LiteralPattern(&pointer, sizeof pointer), SectionKind::ReadOnlyData)) {
            vtables.push_back(hit + sizeof(uintptr_t));
        }
    }
    return vtables;
}

// Set out to the vtable of the class with this RTTI name and log the result. Return whether it has exactly one.
bool LookupVtable(const char* name, const char* className, uintptr_t& out) {
    const std::vector<uintptr_t> vtables = FindVtables(className);
    if (vtables.size() != 1) {
        LogProblem("lookup %s FAILED (required): %zu vtables for %s", name, vtables.size(), className);
        return false;
    }
    out = vtables[0];
    Log("lookup %s: exe+0x%llX", name, static_cast<unsigned long long>(out));
    return true;
}

// Set out to the signature's target and log the result, marked as required or optional for the mod to run. Return
// whether the signature has exactly one match.
bool LookupSignature(const char* name, const Signature& signature, uintptr_t& out, bool required) {
    const std::vector<uintptr_t> hits = FindAll(ParseSignature(signature.text), SectionKind::Code);
    if (hits.size() != 1) {
        LogProblem(required ? "lookup %s FAILED (required): %zu signature matches"
                            : "lookup %s not found (optional): %zu signature matches",
                   name, hits.size());
        return false;
    }
    out = hits[0] + signature.distance;
    Log("lookup %s: exe+0x%llX", name, static_cast<unsigned long long>(out));
    return true;
}

// Set out to the address that the rip-relative lea at the signature's target loads, and log the result, marked as
// required or optional for the mod to run. Return whether the signature has exactly one match.
bool LookupLeaTarget(const char* name, const Signature& signature, uintptr_t& out, bool required) {
    const std::vector<uintptr_t> hits = FindAll(ParseSignature(signature.text), SectionKind::Code);
    int32_t displacement = 0;
    if (hits.size() != 1 || !Read(g_base + hits[0] + signature.distance + 3, displacement)) {
        LogProblem(required ? "lookup %s FAILED (required): %zu signature matches"
                            : "lookup %s not found (optional): %zu signature matches",
                   name, hits.size());
        return false;
    }
    out = hits[0] + signature.distance + 7 + displacement;
    Log("lookup %s: exe+0x%llX", name, static_cast<unsigned long long>(out));
    return true;
}

// Set g_cachedConditionSlot to the slot of ClientCharacterControlActorComponent's vtable that holds the cached condition
// method, and log the result. Leave it null if the vtable, the method or the slot isn't found.
void LookupCachedConditionSlot() {
    uintptr_t vtControlComponent = 0;
    if (!LookupLeaTarget("vtControlComponent", kControlComponentVtableSignature, vtControlComponent, false)) return;
    if (!LookupSignature("cachedCondition", kCachedConditionSignature, g_cachedCondition, false)) return;
    auto* vtable = reinterpret_cast<uintptr_t*>(g_base + vtControlComponent);
    for (size_t i = 0; i < kControlVtableSlots; ++i) {
        uintptr_t entry = 0;
        if (!Read(reinterpret_cast<uintptr_t>(&vtable[i]), entry)) break;
        if (entry == g_base + g_cachedCondition) {
            g_cachedConditionSlot = &vtable[i];
            Log("lookup cachedConditionSlot: %zu", i);
            return;
        }
    }
    LogProblem("lookup cachedConditionSlot not found (optional) in the first %zu slots", kControlVtableSlots);
}

// Set g_worldSystemSlot to the global that kWorldReferenceSignature loads most, and log the result. Return false unless
// it has at least kWorldMinRatio times the references of the next.
bool LookupWorldSystemSlot() {
    std::unordered_map<uintptr_t, int> counts;
    for (const uintptr_t hit : FindAll(ParseSignature(kWorldReferenceSignature), SectionKind::Code)) {
        int32_t displacement = 0;
        if (Read(g_base + hit + 3, displacement)) ++counts[hit + 7 + displacement];
    }
    uintptr_t slot = 0;
    int top = 0, next = 0;
    for (const auto& [address, count] : counts) {
        if (count > top) {
            next = top;
            top = count;
            slot = address;
        } else if (count > next) {
            next = count;
        }
    }
    if (top == 0 || top < kWorldMinRatio * next) {
        LogProblem("lookup worldSystemSlot FAILED (required): %d references, next %d", top, next);
        return false;
    }
    g_worldSystemSlot = slot;
    Log("lookup worldSystemSlot: exe+0x%llX, %d references, next %d", static_cast<unsigned long long>(slot), top, next);
    return true;
}

// Set g_physicsSlot to the 8-aligned offset that 64-bit loads after kPhysicsChainSignature use most, and log the result.
// Return false unless it has at least kWorldMinRatio times the loads of the next aligned offset.
bool LookupPhysicsSlot() {
    std::unordered_map<uint32_t, int> counts;
    for (const uintptr_t hit : FindAll(ParseSignature(kPhysicsChainSignature), SectionKind::Code)) {
        uint8_t rex = 0;
        uint32_t displacement = 0;
        if (Read(g_base + hit + kPhysicsChainRex, rex) && (rex & 0xF8) == 0x48 &&
            Read(g_base + hit + kPhysicsChainDisplacement, displacement) && displacement % 8 == 0) {
            ++counts[displacement];
        }
    }
    uint32_t slot = 0;
    int top = 0, next = 0;
    for (const auto& [displacement, count] : counts) {
        if (count > top) {
            next = top;
            top = count;
            slot = displacement;
        } else if (count > next) {
            next = count;
        }
    }
    if (top == 0 || top < kWorldMinRatio * next) {
        LogProblem("lookup physicsSlot FAILED (required): %d loads, next %d", top, next);
        return false;
    }
    g_physicsSlot = slot;
    Log("lookup physicsSlot: +0x%X, %d loads, next %d", slot, top, next);
    return true;
}

// Run every lookup and log each result. Return whether the mod can run. The key check and condition table are left out
// of that, because without them only the brake reverse and the brake key's slowdown are lost.
bool RunLookups() {
    const ULONGLONG start = GetTickCount64();
    bool ok = LookupLeaTarget("vtActorManager", kActorManagerVtableSignature, g_vtActorManager, true);
    ok &= LookupLeaTarget("vtVehicleComponent", kVehicleComponentVtableSignature, g_vtVehicleComponent, true);
    ok &= LookupVtable("vtRodeoUi", kClassRodeoUi, g_vtRodeoUi);
    ok &= LookupWorldSystemSlot();
    ok &= LookupPhysicsSlot();
    ok &= LookupSignature("hookSite", kHookSiteSignature, g_hookSite, true);
    ok &= LookupSignature("stickSite", kStickSiteSignature, g_stickSite, true);
    LookupSignature("keyCheck", kKeyCheckSignature, g_keyCheck, false);
    LookupSignature("conditionTableCall", kConditionTableCallSignature, g_conditionTableCall, false);
    LookupCachedConditionSlot();
    Log("lookups took %llu ms", GetTickCount64() - start);
    return ok;
}

bool InstallHook() {
    if (!RunLookups()) {
        LogProblem("MOD INACTIVE: a required lookup failed.");
        return false;
    }
    auto hook = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + g_hookSite), OnInputUpdate);
    auto stickHook = safetyhook::MidHook::create(reinterpret_cast<void*>(g_base + g_stickSite), OnStickRead);
    if (!hook || !stickHook) {
        LogProblem("MOD INACTIVE: hooks failed to install.");
        return false;
    }
    g_hook = std::move(*hook);
    g_stickHook = std::move(*stickHook);
    Log("hooks installed at exe+0x%llX and exe+0x%llX", static_cast<unsigned long long>(g_hookSite),
        static_cast<unsigned long long>(g_stickSite));
    const bool rodeoSwitch = InstallRodeoSwitch();
    if (g_keyCheck && g_logging) LogKeyCheckBytes();
    InstallBrakeKey();
    InstallNoInputAnswer();
    std::string missing;
    if (!rodeoSwitch) missing += ", taming minigame pause";
    if (!g_keyCondition) missing += ", brake key";
    if (!g_cachedConditionRead) missing += ", slowing while steering";
    if (missing.empty()) {
        Log("MOD ACTIVE: all features enabled.");
    } else {
        LogProblem("MOD ACTIVE without %s: horse-relative controls work, see the lines above for what's missing",
                   missing.c_str() + 2);
    }
    return true;
}

DWORD WINAPI ModThread(void* param) {
    const std::wstring dir = ModuleDir(static_cast<HMODULE>(param));
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const std::wstring settings = dir + L"\\ProperHorseControls.ini";
    const std::wstring csvPath = dir + L"\\ProperHorseControls.csv";
    g_logPath = dir + L"\\ProperHorseControls.log";
    g_logging = GetPrivateProfileIntW(L"Debug", L"Logging", 0, settings.c_str()) != 0;
    if (g_logging) {
        OpenLog();
        g_csv = _wfsopen(csvPath.c_str(), L"w", _SH_DENYNO);
    } else {
        // Remove files from an earlier run, so that a log existing means this run had a problem.
        DeleteFileW(g_logPath.c_str());
        DeleteFileW(csvPath.c_str());
    }
    if (g_csv) {
        fputs("tick_ms,w,a,s,d,enabled,mounted,mount_key,forward_from_mount,rider_phys_yaw,mount_phys_yaw,"
              "rider_sync_yaw,mount_sync_yaw,speed,travel_yaw,"
              "i0_applied,i0_stick_x,i0_stick_y,i0_angle,i0_relative,i0_camera_yaw,i0_target_yaw,"
              "i1_applied,i1_stick_x,i1_stick_y,i1_angle,i1_relative,i1_camera_yaw,i1_target_yaw,"
              "mount_state,mount_value,mount_vel_x,mount_vel_z,mount_vel,rider_y,mount_package,backward_rate,"
              "raw_stick_x,raw_stick_y,shift,brake_gap,t10\n",
              g_csv);
    }

    LoadSettings(settings);

    // Other mods report crashes when hooking during the first seconds of launch.
    Sleep(20000);
    if (!InstallHook()) return 0;

    bool toggleWas = false, reloadWas = false, wasMounted = false, wasFromMount = false, wasRodeo = false;
    uintptr_t seen[2] = {};
    uintptr_t currentMount = 0;
    bool classified = false, reportedUnknown = false;
    ULONGLONG lastTelemetry = 0;
    std::string package;
    for (;;) {
        Sleep(10);
        const bool toggle = GameFocused() && KeyDown(g_toggleKey);
        if (toggle && !toggleWas) {
            g_enabled = !g_enabled.load();
            Log("mod %s", g_enabled.load() ? "enabled" : "disabled");
        }
        toggleWas = toggle;
        const bool reload = GameFocused() && KeyDown(g_reloadKey);
        if (reload && !reloadWas) {
            Log("reloading settings");
            LoadSettings(settings);
            // Classify the current mount again, so that g_backwardRate takes its new backward speed.
            classified = false;
        }
        reloadWas = reload;
        if (g_logging) LogStateChange();

        const ULONGLONG now = GetTickCount64();
        if (now - lastTelemetry < 100) continue;
        lastTelemetry = now;
        const bool rodeo = RodeoActive();
        if (rodeo != wasRodeo) {
            Log("rodeo %s", rodeo ? "started: mod paused" : "ended");
            wasRodeo = rodeo;
        }
        const Ride ride = ResolveRide();
        if (ride.mounted != wasMounted || ride.forwardFromMount != wasFromMount) {
            Log("mounted=%d key=0x%08X mount_actor=%p facing from %s", ride.mounted ? 1 : 0, ride.mountKey,
                reinterpret_cast<void*>(ride.mount), ride.forwardFromMount ? "mount" : "rider");
            wasMounted = ride.mounted;
            wasFromMount = ride.forwardFromMount;
            if (!ride.mounted) {
                g_conditionLogMount = 0;
                g_mountNoInput = -1;
                g_mountInput = 0;
            }
        }
        if (ride.mount != currentMount) {
            currentMount = ride.mount;
            g_groundMount = 0;
            g_brakeMount = 0;
            g_stepDownMount = 0;
            classified = reportedUnknown = false;
            package.clear();
            if (currentMount) Log("mount appearance: %s", ReadAppearance(currentMount).c_str());
        }
        if (currentMount && !classified) {
            package = ReadPackageName(currentMount);
            if (const GroundMount* ground = FindGroundMount(package)) {
                classified = true;
                g_groundMount = currentMount;
                g_backwardRate = ground->backwardSpeed * kBackwardRatePerSpeed;
                const bool brake = ground->brakeReverse && g_keyCondition;
                if (brake) g_brakeMount = currentMount;
                if (ground->stepDown) g_stepDownMount = currentMount;
                Log("mount package: %s key=0x%08X tick=%llu (controls on, backward speed %.2f m/s, reverse by %s)",
                    package.c_str(), ride.mountKey, now, ground->backwardSpeed, brake ? "brake key" : "backward walk");
            } else if (!reportedUnknown) {
                reportedUnknown = true;
                Log("mount package not recognised: '%s' key=0x%08X tick=%llu (mod inactive)", package.c_str(),
                    ride.mountKey, now);
            }
        }
        for (int i = 0; i < 2; ++i) {
            const uintptr_t actor = g_samples[i].actor.load();
            if (actor != seen[i]) {
                seen[i] = actor;
                Log("input slot %d actor=%p (rider=%p mount=%p)", i, reinterpret_cast<void*>(actor),
                    reinterpret_cast<void*>(ride.rider), reinterpret_cast<void*>(ride.mount));
            }
        }
        if (ride.mounted) WriteTelemetry(ride, package);
    }
}

}  // namespace

// Add owner to the mods holding this mod off when suspended is non-zero, or remove it when zero. The mod stays off while
// any owner remains, and g_enabled is left alone. Can be called from any thread, and repeating a call changes nothing.
extern "C" __declspec(dllexport) void PHC_SetSuspended(const char* owner, int32_t suspended) {
    if (!owner || !*owner) return;
    AcquireSRWLockExclusive(&g_suspendLock);
    int found = -1, empty = -1;
    for (int i = 0; i < static_cast<int>(kMaxSuspendOwners); ++i) {
        if (!g_suspendOwners[i][0]) {
            if (empty < 0) empty = i;
        } else if (strncmp(g_suspendOwners[i], owner, kSuspendOwnerSize - 1) == 0) {
            found = i;
        }
    }
    if (suspended && found < 0 && empty >= 0) {
        strncpy_s(g_suspendOwners[empty], owner, _TRUNCATE);
        ++g_suspendCount;
        Log("suspended by %s (%d holding)", g_suspendOwners[empty], g_suspendCount.load());
    } else if (suspended && found < 0) {
        Log("suspend by %.31s ignored: %zu mods already holding", owner, kMaxSuspendOwners);
    } else if (!suspended && found >= 0) {
        Log("resumed by %s (%d holding)", g_suspendOwners[found], g_suspendCount.load() - 1);
        g_suspendOwners[found][0] = '\0';
        --g_suspendCount;
    }
    ReleaseSRWLockExclusive(&g_suspendLock);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        if (!IsGameProcess()) return TRUE;
        if (HANDLE thread = CreateThread(nullptr, 0, ModThread, module, 0, nullptr)) CloseHandle(thread);
    }
    return TRUE;
}
