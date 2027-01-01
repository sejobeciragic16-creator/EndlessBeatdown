// Endless Beatdown for GTA VI 1.0.2.1 (story mode).
//
//  - Keep punching a mounted NPC for as long as you like, and stay on top for a while when you pause.
//  - Keep stabbing with knives and machetes, corpses included.
//  - The victim goes quiet after a few punches and is dead when you get up.
//
// Two builds: ENDLESS_BEATDOWN_VISE for VISE, which calls vise_plugin_init, and ENDLESS_BEATDOWN_VICEHOOK for ViceHook, where
// DllMain registers a script. ViceHook also starts VISE plugins, so a file with both entries would run twice there.

#include <vise.hpp>
#include <vise_game.hpp>

#include <fstream>
#include <sstream>


#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <vector>

#include "kerosene_addon.h"
#include "platform.hpp"

#define MOD_NAME "Endless Beatdown"
#define MOD_VERSION "1.0"

using vise::NativeHandle;
using vise::Vec3;
using vise::game::joaat32;
namespace native = vise::natives;

namespace {

// ------------------------------------------------------------------------------------------------ Settings

struct Settings {
    bool fists = true;
    int get_up_seconds = 10;  // 0: as the game does it
    bool no_escape = true;
    bool blades = true;
    bool stab_corpses = true;
    bool face_damage = true;
    bool kill_on_release = true;
    bool show_message = true;
} g_settings;

void load_settings()
{
    const auto enabled = [](const wchar_t* key) { return platform::read_setting(key, 1) != 0; };
    g_settings.fists = enabled(L"Fists");
    g_settings.get_up_seconds = std::clamp(platform::read_setting(L"GetUpSeconds", 10), 0, 60);
    g_settings.no_escape = enabled(L"NoEscape");
    g_settings.blades = enabled(L"Blades");
    g_settings.stab_corpses = enabled(L"StabCorpses");
    g_settings.face_damage = enabled(L"FaceDamage");
    g_settings.kill_on_release = enabled(L"KillOnRelease");
    g_settings.show_message = enabled(L"ShowMessage");
}

double now()
{
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// ------------------------------------------------------------------------------------------------ Natives

// Natives the VISE headers have under another name, or without one.
namespace id {
constexpr uint64_t SET_WORST_HEALTH_STATE = 0xD4284D0DB6C62766;  // (ped, state) can't get worse than this
constexpr uint64_t SET_BEST_HEALTH_STATE = 0xFACA287A3CDA126B;   // (ped, state) can't be better than this
constexpr uint64_t GET_HEALTH_STATE = 0x7B4746AD264EF619;
constexpr uint64_t IS_DOWNED = 0x8056C6514B649B62;
constexpr uint64_t FORCE_DOWNED = 0xCE9DC6B2D62696E0;
constexpr uint64_t GET_GRAPPLER = 0x9DD62CE82F48514A;
constexpr uint64_t GET_GRAPPLE_STYLE = 0xF0290C1C8AC4EA52;
constexpr uint64_t BLOCK_MELEE_KIND_ON = 0x66E4AFB22913D6D9;     // (ped, kind) nobody can do this move to ped
constexpr uint64_t UNBLOCK_MELEE_KIND_ON = 0xE938BD84E5FBA373;
constexpr uint64_t BLOCK_MELEE_KIND_BY = 0x934298353F8068EE;     // (ped, kind) ped can't do this move
constexpr uint64_t UNBLOCK_MELEE_KIND_BY = 0x5117488EEC420EA9;
}  // namespace id

// The game's health states.
constexpr int kHurt = 1;     // still on their feet
constexpr int kInjured = 2;  // crawls away and passes out soon
constexpr int kDowned = 3;
constexpr int kDead = 6;

constexpr int kMeleeKinds = 63;
constexpr int kGrappleIdle = 1;  // GET_PED_GRAPPLE_STATE: holding on, no move running

vise::game::NativeInvoker g_game;

int health(NativeHandle ped) { return g_game.call<int32_t>(native::ENTITY::GET_ENTITY_HEALTH, ped); }

void set_health(NativeHandle ped, int value)
{
    g_game.invoke_void(native::ENTITY::SET_ENTITY_HEALTH, ped, int32_t{value}, NativeHandle{}, false, false);
}

int health_state(NativeHandle ped) { return static_cast<int>(g_game.call<uint32_t>(id::GET_HEALTH_STATE, ped)); }

void limit_injuries(NativeHandle ped, int worst) { g_game.invoke_void(id::SET_WORST_HEALTH_STATE, ped, int32_t{worst}); }

void remove_injury_limit(NativeHandle ped) { limit_injuries(ped, kDead); }

bool is_dead(NativeHandle ped) { return g_game.call<bool>(native::PED::IS_PED_DEAD_OR_DYING, ped, true); }

bool exists(NativeHandle entity) { return entity.valid() && g_game.call<bool>(native::ENTITY::DOES_ENTITY_EXIST, entity); }

Vec3 position(NativeHandle entity) { return g_game.call<Vec3>(native::ENTITY::GET_ENTITY_COORDS, entity, true); }

float distance(NativeHandle a, NativeHandle b)
{
    const Vec3 p = position(a), q = position(b);
    const float d = std::hypot(p.x - q.x, p.y - q.y, p.z - q.z);
    return std::isfinite(d) ? d : 9999.0f;
}

bool is_npc(NativeHandle ped, NativeHandle player)
{
    return exists(ped) && !(ped == player) && g_game.call<bool>(native::ENTITY::IS_ENTITY_A_PED, ped) &&
           !g_game.call<bool>(native::PED::IS_PED_A_PLAYER, ped);
}

bool is_grappled_by(NativeHandle ped, NativeHandle player)
{
    return g_game.call<bool>(native::PED::GET_PED_IS_BEING_GRAPPLED, ped) &&
           g_game.call<NativeHandle>(id::GET_GRAPPLER, ped) == player;
}

enum class Weapon { none, blade, other };

Weapon held_weapon(NativeHandle player)
{
    constexpr uint32_t kUnarmed = 0x5595784F;
    constexpr uint32_t kBlades[] = {
        0x8D6185FC,  // Bushcraft Knife
        0x98E79C22,  // Chef's Knife
        0xD5B28DE0,  // Cleaver
        0x4969611C,  // Combat Knife
        0xEC26DA4A,  // Diving Knife
        0xBB98E9A9,  // EDC Knife
        0x1F1A340C,  // Fillet Knife
        0x6B992EEE,  // Hunting Knife
        0xED6E6008,  // Machete
        0xA17B7528,  // Survival Knife
        0x3DEF9F33,  // Switchblade
        0x8A545EC9,  // Vegetable Knife
    };
    const auto weapon = vise::game::Weapon(g_game).current_weapon(player);
    if (!weapon || *weapon == 0 || *weapon == kUnarmed)
        return Weapon::none;
    return std::find(std::begin(kBlades), std::end(kBlades), *weapon) != std::end(kBlades) ? Weapon::blade : Weapon::other;
}

bool in_vehicle(NativeHandle ped) { return g_game.call<bool>(native::PED::IS_PED_IN_ANY_VEHICLE, ped, false, false, false); }

bool control_held(const char* name) { return g_game.call<bool>(native::PAD::IS_CONTROL_PRESSED, int32_t{0}, joaat32(name)); }

// Keeps the controls from the game for this frame. True when one of them has just been pressed.
bool take_over(std::initializer_list<const char*> controls)
{
    bool pressed = false;
    for (const char* name : controls) {
        pressed |= g_game.call<bool>(native::PAD::IS_CONTROL_JUST_PRESSED, int32_t{0}, joaat32(name));
        g_game.invoke_void(native::PAD::DISABLE_CONTROL_ACTION, int32_t{0}, joaat32(name), true);
    }
    return pressed;
}

bool take_over_attack()
{
    return take_over({"input_attack", "input_melee_attack", "input_melee_attack_light", "input_melee_attack_heavy"});
}

bool attack_held()
{
    for (const char* name : {"input_attack", "input_melee_attack", "input_melee_attack_light", "input_melee_attack_heavy",
                             "input_melee_grapple_attack"})
        if (control_held(name))
            return true;
    return platform::attack_held();
}

bool wants_to_move()
{
    for (const char* name : {"input_jump", "input_enter", "input_move_up_only", "input_move_down_only", "input_move_left_only",
                             "input_move_right_only"})
        if (control_held(name))
            return true;
    for (const char* axis : {"input_move_lr", "input_move_ud"})
        if (std::fabs(g_game.call<float>(native::PAD::GET_CONTROL_NORMAL, int32_t{0}, joaat32(axis))) > 0.3f)
            return true;
    return platform::move_held();
}

// A button read from the hardware: true in the frame it goes down.
class Edge {
public:
    bool update(bool held)
    {
        const bool pressed = held && !held_;
        held_ = held;
        return pressed;
    }

private:
    bool held_ = false;
};

// ------------------------------------------------------------------------------------------------ Animations

struct Clip {
    const char* dictionary;
    const char* name;
    float seconds = 0.0f;
};

void request(const Clip& clip) { g_game.invoke_void(native::STREAMING::REQUEST_ANIM_DICT, joaat32(clip.dictionary)); }

bool is_loaded(const Clip& clip) { return g_game.call<bool>(native::STREAMING::HAS_ANIM_DICT_LOADED, joaat32(clip.dictionary)); }

void play(NativeHandle ped, const Clip& clip, float blend, bool loop = false)
{
    struct alignas(16) Parameters {
        uint64_t header = 0;
        uint32_t dictionary = 0;
        uint32_t name = 0;
        float unknown10 = 0.0f;
        float unknown14 = 1.0f;
        float rate = 1.0f;
        float unknown1C = 0.0f;
        float blend_in = 0.0f;
        float blend_out = 0.0f;
        int32_t duration = -1;  // the whole clip
        uint8_t unknown2C[0x38 - 0x2C]{};
        uint64_t flags[3] = {0, 1, 0x8000};
        float unknown50 = -1.0f;
        uint8_t unknown54[0x90 - 0x54]{};
    } parameters;
    static_assert(sizeof(Parameters) == 0x90 && offsetof(Parameters, duration) == 0x28 && offsetof(Parameters, unknown50) == 0x50);
    parameters.dictionary = joaat32(clip.dictionary);
    parameters.name = joaat32(clip.name);
    parameters.blend_in = parameters.blend_out = blend;
    parameters.flags[0] = loop ? 1 : 0;
    g_game.invoke_void(native::TASK::PLAY_ENTITY_SCRIPTED_ANIM, ped, static_cast<const void*>(&parameters));
}

void stop(NativeHandle ped, const Clip& clip, float blend)
{
    g_game.invoke_void(native::TASK::STOP_ANIM_TASK, ped, joaat32(clip.dictionary), joaat32(clip.name), blend);
}

// ------------------------------------------------------------------------------------------------ Wounds

// Every second punch adds a stronger wound, up to a maximum. The game ignores a pack it doesn't have.
void hurt_face(NativeHandle ped, int hits)
{
    constexpr int kMaxStage = 10;
    const int stage = hits / 2;
    if (!g_settings.face_damage || hits % 2 != 0 || stage < 1 || stage > kMaxStage)
        return;
    constexpr const char* kPacks[] = {"TD_MELEE_FACE_L", "TD_MELEE_FACE_R", "TD_MELEE_FACE_JAW"};
    const float strength = std::min(1.0f, 0.3f + 0.1f * static_cast<float>(stage));
    g_game.invoke_void(native::PED::APPLY_PED_DAMAGE_PACK, ped, joaat32(kPacks[stage % 3]), strength, 1.0f);
}

// ------------------------------------------------------------------------------------------------ Killing

void silence(NativeHandle ped)
{
    g_game.invoke_void(native::AUDIO::DISABLE_PED_PAIN_AUDIO, ped, true);
    g_game.invoke_void(native::AUDIO::STOP_PED_SPEAKING, ped, true);
}

// Zero health kills. If the game disagrees, the health state is set to dead.
class Execution {
public:
    void start(NativeHandle ped)
    {
        cancel();
        ped_ = ped;
        started_ = now();
        set_health(ped, 0);
    }

    void tick()
    {
        if (!ped_.valid())
            return;
        const double elapsed = now() - started_;
        if (!exists(ped_) || is_dead(ped_) || elapsed > 3.0) {
            cancel();
        } else if (!forced_ && elapsed > 0.3) {
            forced_ = true;
            g_game.invoke_void(id::SET_BEST_HEALTH_STATE, ped_, int32_t{kDead});
        }
    }

    void cancel()
    {
        if (forced_ && exists(ped_) && !is_dead(ped_))  // a forced death stays, or the victim could wake up again
            g_game.invoke_void(id::SET_BEST_HEALTH_STATE, ped_, int32_t{0});
        ped_ = {};
        forced_ = false;
    }

    bool targets(NativeHandle ped) const { return ped_.valid() && ped_ == ped; }

private:
    NativeHandle ped_{};
    double started_ = 0;
    bool forced_ = false;
} g_execution;

// ------------------------------------------------------------------------------------------------ Letting go

// Somebody let go alive has to stay on their feet. The game makes the injured crawl away and pass out a few seconds later,
// so the victim gets enough health back and can't get worse than hurt for a while.
class Mercy {
public:
    void start(NativeHandle ped, int hp)
    {
        cancel();
        ped_ = ped;
        until_ = now() + kSeconds;
        set_health(ped, std::max(hp, kHealth));
        limit_injuries(ped, kHurt);
    }

    void tick()
    {
        // A new attack counts in full again.
        if (ped_.valid() && (now() > until_ || (now() > until_ - kSeconds + 1.0 && attack_held())))
            cancel();
    }

    void cancel()
    {
        if (exists(ped_))
            remove_injury_limit(ped_);
        ped_ = {};
    }

private:
    static constexpr int kHealth = 110;
    static constexpr double kSeconds = 6.0;

    NativeHandle ped_{};
    double until_ = 0;
} g_mercy;

// ------------------------------------------------------------------------------------------------ Staying mounted

// When nobody punches for about 1.6 s, the game starts its own release move and the player gets up. Melee moves against the
// victim are blocked for a while, so that move can't start. Any input lifts the block.
//
// Only for the position on top of somebody. In the one right after a throw (gs_front_beatdown_hold...) nothing may be
// blocked: the game breaks off the whole grapple within a frame if its release can't start.
class MountLock {
public:
    void update(NativeHandle victim, bool grappled)
    {
        const int state = grappled ? g_game.call<int32_t>(native::PED::GET_PED_GRAPPLE_STATE, victim) : 0;
        if (state != kGrappleIdle || has_input() || !is_mounted(victim)) {
            quiet_since_ = now();
            return unlock();
        }
        const double quiet = now() - quiet_since_;
        if (quiet > g_settings.get_up_seconds)
            unlock();  // the game lets the player get up
        else if (quiet > kIdleSeconds && !locked_)
            lock(victim);
    }

    void start() { quiet_since_ = now(); }

    void unlock()
    {
        if (locked_)
            apply(false);
        locked_ = false;
    }

private:
    static constexpr double kIdleSeconds = 0.7;

    static bool is_mounted(NativeHandle victim)
    {
        const uint32_t style = g_game.call<uint32_t>(id::GET_GRAPPLE_STYLE, victim);
        for (const char* name : {"gs_front_beatdown", "gs_front_beatdown_pt1", "gs_front_beatdown_pt2", "gs_front_beatdown_pt3"})
            if (style == joaat32(name))
                return true;
        return false;
    }

    static bool has_input()
    {
        for (const char* name : {"input_melee_grapple", "input_melee_block", "input_sprint"})
            if (control_held(name))
                return true;
        return attack_held() || wants_to_move();
    }

    void lock(NativeHandle victim)
    {
        victim_ = victim;
        locked_ = true;
        apply(true);
    }

    void apply(bool block) const
    {
        for (int32_t kind = 0; kind < kMeleeKinds; ++kind)
            g_game.invoke_void(block ? id::BLOCK_MELEE_KIND_ON : id::UNBLOCK_MELEE_KIND_ON, victim_, kind);
    }

    NativeHandle victim_{};
    bool locked_ = false;
    double quiet_since_ = 0;
} g_mount_lock;

// ------------------------------------------------------------------------------------------------ Beatdown

// The game ends a beatdown when the victim is knocked out or dies. Limiting how badly it can be hurt keeps it going;
// the limit goes when the player lets go.
class Beatdown {
public:
    bool active() const { return active_; }

    void begin(NativeHandle victim, bool blade)
    {
        const int hp = health(victim);
        if (hp <= 0)
            return;
        *this = Beatdown{};
        g_mercy.cancel();
        victim_ = victim;
        active_ = true;
        blade_ = blade;
        start_health_ = last_health_ = hp;
        last_grip_ = now();
        g_mount_lock.start();
        // The first stab can be lethal. Fists wait for the first punch, so a choke still works as usual.
        if (blade)
            limit(kDowned);
    }

    void tick(NativeHandle player, bool armed)
    {
        if (!exists(victim_) || is_dead(victim_) || distance(player, victim_) > kReleaseDistance)
            return end();
        if (blade_) {
            if (!armed)
                return end();
        } else {
            const bool grappled = is_grappled_by(victim_, player);
            g_mount_lock.update(victim_, grappled);
            if (grappled) {
                last_grip_ = now();
                if (g_settings.no_escape && !tamed_)
                    tame(true);
            } else if (now() - last_grip_ > (lethal() ? kLethalGripTimeout : kGripTimeout)) {
                return end();
            }
        }
        track_damage();
    }

    void end()
    {
        if (!active_)
            return;
        g_mount_lock.unlock();
        if (tamed_ && exists(victim_) && !(lethal() && g_settings.kill_on_release))
            tame(false);
        const Beatdown done = *this;
        *this = Beatdown{};
        if (!exists(done.victim_) || !done.limited_)
            return;
        remove_injury_limit(done.victim_);
        if (is_dead(done.victim_))
            return;
        if (done.lethal() && g_settings.kill_on_release) {
            g_execution.start(done.victim_);
        } else if (!done.blade_ && done.hits_ > 0) {
            g_mercy.start(done.victim_, done.start_health_ - done.damage_);
        }
    }

private:
    static constexpr float kReleaseDistance = 3.0f;
    static constexpr double kGripTimeout = 0.5;
    static constexpr double kLethalGripTimeout = 0.1;  // before the victim starts to get up
    static constexpr int kLethalHits = 6;
    static constexpr double kSameHitSeconds = 0.2;  // one punch can take health in several steps
    static constexpr int kRefill = 120;
    static constexpr int kWeakRefill = 90;

    bool lethal() const { return blade_ ? downed_ : hits_ >= kLethalHits; }

    // Out cold: no more cries, and no kicking the player off.
    void knock_out()
    {
        out_cold_ = true;
        silence(victim_);
        if (!tamed_)
            tame(true);
    }

    // The victim can't kick the player off, counter or break free.
    void tame(bool on)
    {
        constexpr int32_t kDisableCounterAttacks = 165;
        tamed_ = on;
        g_game.invoke_void(native::PED::SET_PED_CONFIG_FLAG, victim_, kDisableCounterAttacks, on);
        for (int32_t kind = 0; kind < kMeleeKinds; ++kind)
            g_game.invoke_void(on ? id::BLOCK_MELEE_KIND_BY : id::UNBLOCK_MELEE_KIND_BY, victim_, kind);
    }

    void limit(int worst)
    {
        limit_injuries(victim_, worst);
        limited_ = true;
    }

    void track_damage()
    {
        int hp = health(victim_);
        if (hp < last_health_) {
            const bool new_hit = blade_ || now() - last_hit_ > kSameHitSeconds;
            hits_ += new_hit;
            last_hit_ = now();
            damage_ += last_health_ - hp;
            if (!limited_)
                limit(kInjured);
            // The limit also holds the health points, and hits below it would do nothing. Refilling makes every punch count.
            if (!blade_) {
                if (new_hit)
                    hurt_face(victim_, hits_);
                if (lethal() && !out_cold_)
                    knock_out();
                // A fresh victim fights back more, so it is only filled up as far as the next punch needs.
                set_health(victim_, g_settings.no_escape ? kWeakRefill : std::max(start_health_, kRefill));
                hp = health(victim_);
            }
        }
        if (blade_ && !downed_ && (health_state(victim_) >= kDowned || damage_ >= start_health_)) {
            downed_ = true;
            if (!g_game.call<bool>(id::IS_DOWNED, victim_))
                g_game.call<bool>(id::FORCE_DOWNED, victim_);
            hp = health(victim_);
        }
        if (hp < 1) {
            set_health(victim_, 1);
            hp = health(victim_);
        }
        last_health_ = hp;
    }

    NativeHandle victim_{};
    bool active_ = false, blade_ = false, limited_ = false, downed_ = false, out_cold_ = false, tamed_ = false;
    int start_health_ = 0, last_health_ = 0, damage_ = 0, hits_ = 0;
    double last_grip_ = 0, last_hit_ = -1;
} g_beatdown;

// ------------------------------------------------------------------------------------------------ Corpses

// Addresses in the 1.0.2.1 image. Without them only the current melee target is considered.
namespace image {
constexpr uint32_t kTimestamp = 0x6AF783D4;
constexpr uint64_t kPedPool = 0x0ABB6918;
constexpr uint64_t kHandleToPed = 0x0526E340;
constexpr uint64_t kPedToHandle = 0x002A6520;
using HandleToPed = void* (*)(const NativeHandle*);
using PedToHandle = void (*)(void*, NativeHandle*, int);

uint64_t base = 0;
HandleToPed handle_to_ped = nullptr;
PedToHandle ped_to_handle = nullptr;

void bind(uint64_t image_base, uint32_t timestamp)
{
    constexpr uint8_t kExpected[16] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0xE8, 0x86, 0x8F,
                                       0x1C, 0xFB, 0x48, 0x85, 0xC0, 0x74, 0x1E, 0x48};
    uint8_t code[sizeof kExpected];
    if (timestamp != kTimestamp || !platform::read_memory(image_base + kHandleToPed, code, sizeof code) ||
        std::memcmp(code, kExpected, sizeof code) != 0)
        return;
    base = image_base;
    handle_to_ped = reinterpret_cast<HandleToPed>(image_base + kHandleToPed);
    ped_to_handle = reinterpret_cast<PedToHandle>(image_base + kPedToHandle);
}

struct Pool {
    uint64_t storage;
    uint32_t stride, capacity, used, reserved;
    uint64_t pages, free_head, slots;
    uint32_t mask, padding;
};

bool is_settled(NativeHandle handle)  // a ped that is still being built has all-ones parts
{
    constexpr uint32_t kUnset = 0xFFFFFFFF;
    return handle.valid() && static_cast<uint32_t>(handle.lo) != kUnset && static_cast<uint32_t>(handle.lo >> 32) != kUnset &&
           static_cast<uint32_t>(handle.hi) != kUnset && static_cast<uint32_t>(handle.hi >> 32) != kUnset;
}

template <typename Visit>
bool for_each_ped(Visit visit)
{
    uint64_t address = 0;
    Pool pool{};
    if (!base || !platform::read_memory(base + kPedPool, &address, sizeof address) ||
        !platform::read_memory(address, &pool, sizeof pool) || pool.capacity == 0 || pool.capacity > 16384 ||
        pool.mask == 0 || pool.stride < 0xA0 || pool.stride > 0x4000)
        return false;
    std::vector<uint32_t> slots(pool.capacity);
    if (!platform::read_memory(pool.slots, slots.data(), slots.size() * sizeof(uint32_t)))
        return false;
    for (uint32_t i = 0; i < pool.capacity; ++i) {
        if ((slots[i] & pool.mask) != pool.mask)
            continue;
        void* const ped = reinterpret_cast<void*>(pool.storage + uint64_t{i} * pool.stride);
        alignas(16) NativeHandle handle{};
        ped_to_handle(ped, &handle, 2);
        if (is_settled(handle) && handle_to_ped(&handle) == ped)
            visit(handle);
    }
    return true;
}
}  // namespace image

constexpr float kCorpseReach = 1.9f;

NativeHandle nearest_corpse(NativeHandle player, NativeHandle target)
{
    // A living opponent comes first: then the game fights as usual.
    if (is_npc(target, player) && !is_dead(target) && distance(player, target) < 3.5f)
        return {};
    NativeHandle nearest{};
    float nearest_distance = kCorpseReach;
    const auto consider = [&](NativeHandle ped) {
        if (!is_npc(ped, player) || !is_dead(ped))
            return;
        const float d = distance(player, ped);
        if (d < nearest_distance) {
            nearest_distance = d;
            nearest = ped;
        }
    };
    if (!image::for_each_ped(consider))
        consider(target);
    return nearest;
}

// Looks for a corpse four times a second.
class CorpseFinder {
public:
    NativeHandle update(NativeHandle player, NativeHandle target)
    {
        if (now() - searched_at_ > 0.25) {
            searched_at_ = now();
            corpse_ = nearest_corpse(player, target);
        }
        if (!exists(corpse_))
            corpse_ = {};
        return corpse_;
    }

    void forget() { corpse_ = {}; }

private:
    NativeHandle corpse_{};
    double searched_at_ = -1;
};

// The game kicks corpses even with a knife in hand. Near one, the attack buttons are taken over and play the game's own
// ground stab instead.
class CorpseStabber {
public:
    void tick(NativeHandle player, NativeHandle target, bool armed)
    {
        if (playing_ && now() - stabbed_at_ > kStabSeconds)
            cancel(player);
        if (!armed || !g_settings.stab_corpses || g_beatdown.active() || is_dead(player) || in_vehicle(player)) {
            finder_.forget();
            cancel(player);
            return;
        }
        if (!requested_) {
            for (const Clip& clip : kClips)
                request(clip);
            requested_ = true;
        }
        const NativeHandle corpse = finder_.update(player, target);
        if (!corpse.valid())
            return;
        const bool clicked = mouse_.update(platform::attack_held());
        if ((take_over_attack() || clicked) && now() - stabbed_at_ > kStabInterval)
            stab(player, corpse);
    }

    void cancel(NativeHandle player)
    {
        if (playing_)
            stop(player, *playing_, 0.25f);
        playing_ = nullptr;
    }

private:
    static constexpr Clip kClips[] = {
        {"gameplay@melee@blade@chr_jason@vs_chr_base@noncombat", "att_ground_d1_v1"},
        {"gameplay@melee@blade@chr_base_female@vs_chr_base@noncombat@variations", "att_ground_d1_v2"},
    };
    static constexpr double kStabInterval = 0.75;
    static constexpr double kStabSeconds = 1.5;

    void stab(NativeHandle player, NativeHandle corpse)
    {
        const Clip* clip = &kClips[count_ % 3 == 2 ? 1 : 0];
        if (!is_loaded(*clip))
            clip = clip == &kClips[0] ? &kClips[1] : &kClips[0];
        if (!is_loaded(*clip)) {
            requested_ = false;  // ask again
            return;
        }
        const Vec3 from = position(player), to = position(corpse);
        if (std::hypot(to.x - from.x, to.y - from.y) > 0.2f)
            g_game.invoke_void(native::ENTITY::SET_ENTITY_HEADING, player, std::atan2(from.x - to.x, to.y - from.y));
        play(player, *clip, 0.125f);
        playing_ = clip;
        stabbed_at_ = now();
        ++count_;
    }

    CorpseFinder finder_;
    Edge mouse_;
    const Clip* playing_ = nullptr;
    double stabbed_at_ = -10;
    int count_ = 0;
    bool requested_ = false;
} g_corpse_stabber;

// ------------------------------------------------------------------------------------------------ Main loop

enum class Loader { none, vise, vicehook };
std::atomic<Loader> g_loader{Loader::none};
std::atomic<bool> g_running{false};  // the player has been seen in the world

NativeHandle player_ped() { return g_game.call<NativeHandle>(native::PLAYER::PLAYER_PED_ID); }

struct FightClubVenue {
    float x, y, z, radius;
};

std::vector<FightClubVenue> load_fight_club_venues()
{
    std::vector<FightClubVenue> venues;
    const char* paths[] = {
        "mods\\FightClub\\venues.txt",
        "plugins\\FightClub\\venues.txt",
        "FightClub\\venues.txt"
    };

    std::ifstream file;
    for (const char* path : paths) {
        file.open(path);
        if (file.is_open())
            break;
    }
    if (!file.is_open())
        return venues;

    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#' || line[0] == '@')
            continue;

        std::stringstream ss(line);
        std::string name, sx, sy, sz, srad;
        if (std::getline(ss, name, '|') &&
            std::getline(ss, sx, '|') &&
            std::getline(ss, sy, '|') &&
            std::getline(ss, sz, '|') &&
            std::getline(ss, srad, '|')) {
            try {
                FightClubVenue v{};
                v.x = std::stof(sx);
                v.y = std::stof(sy);
                v.z = std::stof(sz);
                v.radius = std::stof(srad) + 10.0f; // ring radius + 10m apron buffer
                venues.push_back(v);
            } catch (...) {
                // ignore malformed lines
            }
        }
    }
    return venues;
}

std::atomic<bool> g_in_fight_club{ false };
bool in_fight_club(Vec3 pos)
{
    static const std::vector<FightClubVenue> kVenues = load_fight_club_venues();
    for (const FightClubVenue& v : kVenues) {
        if (std::hypot(pos.x - v.x, pos.y - v.y, pos.z - v.z) <= v.radius)
            return true;
    }
    return false;
}

void clean_up();

void update()
{
    if (!g_game.ready())
        return;
    const NativeHandle player = player_ped();
    if (!exists(player))
        return;

    if (in_fight_club(position(player))) {
        g_in_fight_club = true;
        clean_up();
        return;
    }
    g_in_fight_club = false;
    g_running = true;

    const Weapon weapon = held_weapon(player);
    const bool armed = weapon == Weapon::blade;
    const NativeHandle target = g_game.call<NativeHandle>(native::PED::GET_MELEE_TARGET_FOR_PED, player);
    g_execution.tick();
    g_mercy.tick();

    if (is_dead(player)) {
        g_beatdown.end();
        g_corpse_stabber.cancel(player);
        return;
    }
    if (g_beatdown.active()) {
        g_beatdown.tick(player, armed);
    } else if (is_npc(target, player) && !is_dead(target) && !g_execution.targets(target)) {
        if (!armed && g_settings.fists && is_grappled_by(target, player))
            g_beatdown.begin(target, false);
        else if (armed && g_settings.blades && g_game.call<bool>(native::PED::IS_PED_IN_MELEE_COMBAT, player) &&
                 distance(player, target) <= 3.0f)
            g_beatdown.begin(target, true);
    }
    g_corpse_stabber.tick(player, target, armed);
}

void clean_up();
std::atomic<bool> g_enabled{true};      // the switch in the Kerosene menu
std::atomic<double> g_milliseconds{0};  // what the mod takes per frame, on average

void tick()
{
    static bool running = true;
    const double start = now();
    try {
        if (g_enabled) {
            running = true;
            update();
        } else if (running) {
            running = false;
            clean_up();
        }
    } catch (...) {
        // never let an exception reach the game
    }
    g_milliseconds = g_milliseconds * 0.98 + (now() - start) * 1000.0 * 0.02;
}

void clean_up()
{
    if (!g_game.ready())
        return;
    g_beatdown.end();
    g_mercy.cancel();
    g_execution.cancel();
    if (const NativeHandle player = player_ped(); exists(player)) {
        g_corpse_stabber.cancel(player);
    }
}

}  // namespace

#ifndef ENDLESS_BEATDOWN_VICEHOOK
// ---------------------------------------------------------------------------------------------------- VISE

namespace {
vise::Host g_vise;
vise_handle_t g_vise_tick{};

void VISE_CALL on_vise_tick(void*, double) { tick(); }
}  // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    try {
        const vise::Host api(host);
        if (const auto status = api.check(); status != VISE_OK)
            return status;
        if (g_loader != Loader::none)
            return VISE_ERR_ALREADY_REGISTERED;
        if (const auto status = vise::fill_info(info, "endless-beatdown", MOD_VERSION, MOD_NAME); status != VISE_OK)
            return status;

        load_settings();
        vise_target_image_info_v1 target{};
        target.size = sizeof target;
        if (host->target_image && host->target_image(host->ctx, &target) == VISE_OK)
            image::bind(target.base_address, target.coff_timestamp);

        g_game.bind(api);
        if (const auto status = api.register_tick(&on_vise_tick, nullptr, &g_vise_tick); status != VISE_OK)
            return status;
        g_vise = api;
        g_loader = Loader::vise;
        return VISE_OK;
    } catch (...) {
        return VISE_ERR_INTERNAL;
    }
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_loader != Loader::vise || g_vise.get() != host)
        return;
    try {
        (void)g_vise.unregister_tick(g_vise_tick);
        clean_up();
    } catch (...) {
    }
    g_loader = Loader::none;
}
#endif

#ifndef ENDLESS_BEATDOWN_VISE
// ------------------------------------------------------------------------------------------------ ViceHook

// The mod talks to the game through a VISE host table. This one forwards to ViceHook's exports (sdk/inc/main.h).
namespace vicehook {

struct Exports {
    void (*script_register)(void* module, void (*main)()) = nullptr;
    void (*script_wait)(uint32_t milliseconds) = nullptr;
    void (*unload_handler_register)(void* module, void (*handler)()) = nullptr;
    void (*native_init)(uint64_t native) = nullptr;
    void (*native_push)(uint64_t cell) = nullptr;
    uint64_t* (*native_call)() = nullptr;
    void* (*game_base)() = nullptr;

    bool complete() const
    {
        return script_register && script_wait && native_init && native_push && native_call && game_base;
    }
} exports;

vise_status_t VISE_CALL query_capability(void*, vise_str_view_t name, int32_t* present)
{
    *present = vise::view(name) == "natives" ? 1 : 0;
    return VISE_OK;
}

vise_status_t VISE_CALL invoke_native(void*, uint64_t native, vise_native_ctx_v1* call)
{
    exports.native_init(native);
    std::for_each_n(call->args, call->arg_count, exports.native_push);
    const uint64_t* const result = exports.native_call();
    if (!result)
        return VISE_ERR_UNAVAILABLE;
    std::copy_n(result, VISE_NATIVE_MAX_RETURNS, call->returns);
    call->return_count = VISE_NATIVE_MAX_RETURNS;
    return VISE_OK;
}

vise_host_api_v1 host_table{};

void bind_image()
{
    const uint64_t base = reinterpret_cast<uint64_t>(exports.game_base());
    uint32_t header = 0, timestamp = 0;
    if (base && platform::read_memory(base + 0x3C, &header, sizeof header) &&
        platform::read_memory(base + header + 8, &timestamp, sizeof timestamp))
        image::bind(base, timestamp);
}

void start()
{
    host_table.size = sizeof host_table;
    host_table.abi_major = VISE_ABI_MAJOR;
    host_table.abi_minor = VISE_ABI_MINOR;
    host_table.query_capability = query_capability;
    host_table.invoke_native = invoke_native;
    load_settings();
    bind_image();
    g_game.bind(&host_table);
    g_loader = Loader::vicehook;
}

[[maybe_unused]] void script_main()
{
    start();
    for (;;) {
        tick();
        exports.script_wait(0);
    }
}

[[maybe_unused]] void on_unload()
{
    if (g_loader == Loader::vicehook)
        clean_up();
    g_loader = Loader::none;
}

}  // namespace vicehook

#ifdef _WIN32
BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason != DLL_PROCESS_ATTACH)
        return TRUE;
    DisableThreadLibraryCalls(module);
    const HMODULE hook = GetModuleHandleW(L"ViceHook.dll");
    if (!hook)
        return TRUE;

    auto& api = vicehook::exports;
    const auto find = [hook](auto& function, const char* name) {
        function = platform::find_export<std::remove_reference_t<decltype(function)>>(hook, name);
    };
    find(api.script_register, "scriptRegister");
    find(api.script_wait, "scriptWait");
    find(api.unload_handler_register, "unloadHandlerRegister");
    find(api.native_init, "nativeInit");
    find(api.native_push, "nativePush64");
    find(api.native_call, "nativeCall");
    find(api.game_base, "getGameBase");
    if (!api.complete())
        return TRUE;
    api.script_register(module, vicehook::script_main);
    if (api.unload_handler_register)
        api.unload_handler_register(module, vicehook::on_unload);
    return TRUE;
}
#endif
#endif

// ------------------------------------------------------------------------------------------------ Kerosene

// Optional: with Kerosene installed, a short message says that the mod is running.
namespace {
const KeroseneApiV1* g_kerosene = nullptr;

void KEROSENE_CALL on_kerosene_tick(void*, double seconds)
{
    static double waited = 0;
    static bool shown = false;
    if (shown || !g_kerosene || !g_settings.show_message || !g_running)
        return;
    waited += seconds;
    if (waited < 4.0)
        return;
    shown = true;
    g_kerosene->notify(g_kerosene->context, g_loader == Loader::vicehook ? MOD_NAME " " MOD_VERSION " loaded (ViceHook)"
                                                                         : MOD_NAME " " MOD_VERSION " loaded (VISE)");
}

template <bool Settings::*Setting>
void KEROSENE_CALL on_setting(void*, int32_t value)
{
    g_settings.*Setting = value != 0;
}

void KEROSENE_CALL on_enabled(void*, int32_t value) { g_enabled = value != 0; }

void KEROSENE_CALL on_time(void*, char* out, uint32_t capacity) { std::snprintf(out, capacity, "%.3f ms", g_milliseconds.load()); }

void KEROSENE_CALL on_get_up(void*, int32_t value) { g_settings.get_up_seconds = value; }

void add_menu(const KeroseneApiV1* api)
{
    if (!api->menu_create || !api->add_toggle)
        return;
    const KeroMenu page = api->menu_create(api->context, MOD_NAME);
    if (!page)
        return;
    api->add_toggle(api->context, page, "Mod enabled", "Off: the mod does nothing at all, as if it wasn't installed.", g_enabled,
                    on_enabled, nullptr);
    if (api->add_int)
        api->add_int(api->context, page, "Get up after", "Seconds without a punch until you get up. 0: as the game does it.",
                     g_settings.get_up_seconds, 0, 60, 1, "%d s", on_get_up, nullptr);
    api->add_toggle(api->context, page, "No escape", "Somebody you grab can't kick you off or break free.", g_settings.no_escape,
                    on_setting<&Settings::no_escape>, nullptr);
    if (api->add_info)
        api->add_info(api->context, page, "Time per frame", "What this mod takes. At 30 fps a frame has 33 ms.", on_time, nullptr);
}
}  // namespace

extern "C" KEROSENE_EXPORT int32_t KEROSENE_CALL kerosene_addon_info(KeroseneAddonInfoV1* info)
{
    if (!info)
        return KEROSENE_BAD_ARG;
    *info = {};
    info->size = sizeof *info;
    info->abi_major = KEROSENE_ADDON_ABI_MAJOR;
    info->abi_minor = 0;
    std::strcpy(info->id, "endlessbeatdown");
    std::strcpy(info->name, MOD_NAME);
    std::strcpy(info->version, MOD_VERSION);
    return KEROSENE_OK;
}

extern "C" KEROSENE_EXPORT int32_t KEROSENE_CALL kerosene_addon_init(const KeroseneApiV1* api)
{
    if (!api || api->abi_major != KEROSENE_ADDON_ABI_MAJOR)
        return KEROSENE_UNSUPPORTED_ABI;
    g_kerosene = api;
    add_menu(api);
    return api->register_tick(api->context, on_kerosene_tick, nullptr);
}

extern "C" KEROSENE_EXPORT void KEROSENE_CALL kerosene_addon_shutdown() { g_kerosene = nullptr; }
