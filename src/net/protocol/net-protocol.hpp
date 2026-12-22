#pragma once
#include <cmath>

#include <cstdint>
#include <cstddef>
#include <cstring>

#ifndef NET_PROTOCOL_HAS_STRINGID
using NetSid64 = uint64_t;
#endif

constexpr uint32_t kNetMagic = 0x4F523254;   // 'T2RO'
constexpr uint16_t kProtocolVersion = 80;         // co-op: 42 NEVT_COOP_ENEMY, 43 CoopEnemies, 44 NEVT_COOP_WHERE, 45 CoopAlive, 46 NEVT_COOP_HURT, 47 CoopWhereEvent.life, 48 .difficulty, 49 NEVT_COOP_ENEMY_FIRE, 50 world sync (pickups / doors), 51 CoopWhereEvent.flags, 52 CoopEnemyAnim, 53 CoopEnemyAnim.pos/rot, 54 CoopLogChunk / CoopLogAck, 55 CoopHurtEvent.attacker, 56 anim clips carry the engine's d1, 57 CoopPose, 58 CoopVictimPose, 59 CoopCombatAnim, 60 kMaxNetPlayers 8, 61 CoopCombatPose, 62 packed 0x0F / leg-fix-ik / repeated clip d1 in the anim codec, 63 poses as smallest-three 32-bit quaternions, 64 NEVT_COOP_MUSIC / NEVT_COOP_VOX, 65 NEVT_COOP_ALERT, 66 NEVT_COOP_CUTSCENE, 67 NEVT_COOP_STEALTH, 68 kCoopWhereHostInCutscene, 69 NEVT_COOP_PART, 70 CoopCutsceneEvent.interact, 71 NEVT_COOP_INTERACT, 72 CoopCutsceneEvent.late + NEVT_COOP_OBJMOVE, 73 NEVT_COOP_CUTSKIP, 74 CoopObjMoveEvent.home, 75 NEVT_COOP_RIDE, 76 kCoopWhereNoReturn + NEVT_COOP_NRRUN, 77 CoopNrRunEvent.pickTask / trapdoor values, 78 CoopNrRunEvent: the picked encounter, run progress, wave countdown, 79 CoopBones + skelId in the pose packets, CoopEnemyState.flags fight bits, 80 NEVT_COOP_SHADERS
constexpr uint16_t kNetDefaultPort = 7777;
constexpr int      kMaxAnimCmdDwords = 1280;
constexpr int      kMaxNetPlayers = 8;   // co-op: 2 players + replay slots for streamed enemies (2..5) and melee (7)
constexpr int      kNetNameLen = 24;           // player display name
constexpr int      kNetLookLen = 40;           // look/model string ("marlene-player")
constexpr uint8_t  kInvalidSlot = 0xFF;
constexpr uint8_t  kBroadcastSlot = 0xFF;         // event target: everyone
constexpr float    kNetTimeoutSeconds = 45.0f;        // silence -> peer dropped (co-op: 45 s -- a joining partner sends nothing during a loading screen)
constexpr float    kHelloResendSeconds = 0.5f;         // client join retry
constexpr float    kJoinGiveUpSeconds = 10.0f;
constexpr float    kEventResendSeconds = 0.1f;         // reliable event retry
constexpr float    kEventExpireSeconds = 5.0f;         // give up resending after
constexpr int      kMaxPerks = 16;

enum class NetPacketType : uint8_t {
    Hello = 1,   // client -> host : "let me in" (HelloPayload)
    Welcome = 2,   // host -> client : "you are slot N" (RosterPayload, yourSlot set)
    Reject = 3,   // host -> client : version mismatch / server full (RejectPayload)
    Roster = 4,   // host -> all    : membership changed (RosterPayload)
    State = 5,   // both ways      : PlayerNetState (+ embedded reliable events)
    Goodbye = 6,   // either way     : clean disconnect
    AnimCmd = 7,   // both ways      : AnimCmdPayload -- the sender's captured AnimCmdList
    CoopEnemies = 8, // host -> all  : CoopEnemiesPayload -- co-op: where the host's enemies are
    CoopAlive = 9,   // host -> all  : CoopAlivePayload -- co-op: every enemy alive on the host (late-join reconcile)
    CoopEnemyAnim = 10, // both ways : CoopEnemyAnimPayload -- co-op: an enemy's animation while it reacts to our melee
    CoopLogChunk = 11,  // both ways : CoopLogChunkPayload -- co-op: a piece of the sender's tlou2-coop.log
    CoopLogAck = 12,    // both ways : CoopLogAckPayload -- co-op: "I have your log up to this byte"
    CoopPose = 13,      // both ways : CoopPosePayload -- co-op: the sender's finished body pose (during executions)
    CoopVictimPose = 14, // both ways : CoopVictimPosePayload -- co-op: the execution victim's pose + placement
    CoopCombatAnim = 15, // host -> partner : CoopEnemyAnimPayload -- co-op: the animation of the enemy fighting the partner (unused since M3.58)
    CoopCombatPose = 16, // host -> partner : CoopVictimPosePayload -- co-op: the finished pose + placement of an enemy fighting the partner (M3.137: also the partner's melee victim -> host)
    CoopBones = 17,     // both ways : CoopBonesPayload -- co-op: the joint names of a skeleton whose pose is streamed
};

enum class NetRejectReason : uint8_t {
    VersionMismatch = 1,
    ServerFull = 2,
};

#pragma pack(push, 1)

struct NetPacketHeader {
    uint32_t magic;        // kNetMagic
    uint16_t version;      // kProtocolVersion
    uint8_t  type;         // NetPacketType
    uint8_t  senderSlot;
    uint32_t sequence;
};
static_assert(sizeof(NetPacketHeader) == 12, "header layout");

struct HelloPayload {
    char name[kNetNameLen];
    char look[kNetLookLen];
};
static_assert(sizeof(HelloPayload) == 64, "HelloPayload layout");

constexpr uint8_t kTeamUnknown = 0xFF;

struct RosterEntry {
    uint8_t slot;
    uint8_t active;                 // 1 = occupied
    uint8_t team;                   // matchmaker team (0=Seraphites, 1=WLF; kTeamUnknown=unresolved).
    // Host-authoritative: the host stamps it from its complete match
    // roster, so no client depends on its own private matchmaker copy.
    char    name[kNetNameLen];
    char    look[kNetLookLen];
};
static_assert(sizeof(RosterEntry) == 67, "RosterEntry layout");

struct RosterPayload {
    uint8_t     yourSlot;           // only meaningful in Welcome; kInvalidSlot otherwise
    uint8_t     count;              // entries used
    RosterEntry players[kMaxNetPlayers];
};
static_assert(sizeof(RosterPayload) == 2 + 67 * kMaxNetPlayers, "RosterPayload layout (grows with kMaxNetPlayers)");

struct RejectPayload {
    uint8_t  reason;                // NetRejectReason
    uint16_t hostVersion;
};
static_assert(sizeof(RejectPayload) == 3, "RejectPayload layout");

struct PlayerNetState {
    float posX, posY, posZ;
    float rotX, rotY, rotZ, rotW;
    uint8_t isAiming;
    uint8_t isCrouched;
    uint8_t isProne;
    uint8_t isSprinting;
    uint8_t isJumping;
    uint8_t isFiring;
    uint8_t isReloading;
    uint8_t inMelee;
    uint8_t inDebugFly;
    uint8_t inBackpack;
    uint8_t isMnk;
    // Weapon-IK feather fade, 0..255 == 0..1. The engine's gate for two-handed weapon
    // grip IK: 0 while the weapon is stowed, ramps across draw/holster, 1 with it out.
    // Read off the local player's own arm controller (engine::GetWeaponIkFade) and
    // replayed onto the puppet as the weapon-ik-feather MASTER weight -- the puppet
    // cannot derive it itself (our replay replaces its anim-state layer walk wholesale,
    // so ND's own NPC emitter never runs and the IK is never applied).
    uint8_t weaponIk;
    uint8_t aimSideLeft;
    NetSid64 weaponId;
    NetSid64 meleeAction;
    uint32_t shotCount;
    float    health;
    float camPosX, camPosY, camPosZ;
    float camRotX, camRotY, camRotZ, camRotW;
    float    animSpine[20];
    uint16_t eventBytes;
    uint8_t  eventBuf[1024];
};
static_assert(offsetof(PlayerNetState, eventBuf) == 175, "PlayerNetState fixed-part layout");
static_assert(sizeof(PlayerNetState) == 1199, "PlayerNetState layout");

inline size_t NetStateWireSize(uint16_t eventBytes)
{
    return offsetof(PlayerNetState, eventBuf) + eventBytes;
}


constexpr int kMaxAnimCmdBytes = 4068;
struct AnimCmdPayload {
    uint32_t skelId; // sender's ArtItemSkeleton id (*(u32*)(skel+52))
    uint32_t sendMs;
    uint8_t  dictEpoch;
    uint16_t bits;
    uint8_t  data[kMaxAnimCmdBytes];
};
static_assert(offsetof(AnimCmdPayload, data) == 11, "AnimCmdPayload fixed-part layout");
static_assert(sizeof(AnimCmdPayload) == 4079, "AnimCmdPayload layout");

inline size_t NetAnimCmdWireSize(uint16_t bits)
{
    return offsetof(AnimCmdPayload, data) + ((static_cast<size_t>(bits) + 7u) / 8u);
}

constexpr size_t kMaxPacketSize = sizeof(NetPacketHeader) + sizeof(PlayerNetState);

constexpr size_t kPathMtuPayload = 1472;

enum NetEventType : uint8_t {
    NEVT_OPEN_DOOR,          // DoorOpenEvent
    NEVT_CHAT,               // string
    NEVT_THROWPROJECTILE,    // ProjectileThrowEvent
    NEVT_TAKE_DAMAGE,        // PlayerDamageEvent
    NEVT_PLAYER_DEATH,       // PlayerDeathEvent
    NEVT_PLAYER_MELEE_ATTACK,// melee action sid
    NEVT_MATCH_TIMER_SYNC,   // MatchStateSync
    NEVT_FIRE_SHOT,          // FireShotEvent
    NEVT_MATCH_OVER,         // MatchOverEvent
    NEVT_MARK_PLAYER,        // AimMarkEvent
    NEVT_VOX_LINE,           // VoxLineEvent
    NEVT_RESPAWN_REQUEST,
    NEVT_RESPAWN_GRANT,
    NEVT_PING,
    NEVT_SUSPICIOUS_PROCESS,
    NEVT_DEBUGGING,
    NEVT_PLAYER_EXECUTION,   // ExecutionEvent -- the move is starting, play your half
    NEVT_EXECUTION_REQUEST,  // ExecutionRequestEvent -- may I execute you?
    NEVT_EXECUTION_REPLY,    // ExecutionReplyEvent   -- yes / no
    NEVT_COOP_ENEMY,         // CoopEnemyEntry[n]     -- co-op: enemy health / death changes
    NEVT_COOP_WHERE,         // CoopWhereEvent        -- co-op: host -> partner, "this is where I am"
    NEVT_COOP_HURT,          // CoopHurtEvent         -- co-op: "your character got hit here", to its owner
    NEVT_COOP_ENEMY_FIRE,    // NetSid64              -- co-op: host -> partner, this enemy just fired
    NEVT_COOP_PICKUP,        // NetSid64              -- co-op: this pickup was taken here, remove it there
    NEVT_COOP_TAKEN,         // CoopSidList           -- co-op: host -> partner, pickups taken so far (late join)
    NEVT_COOP_DOORS,         // CoopDoorList          -- co-op: host -> partner, doors opened so far (late join)
    NEVT_COOP_MUSIC,         // CoopMusicEvent        -- co-op: host -> partner, the music playlist playing here
    NEVT_COOP_VOX,           // CoopVoxEvent          -- co-op: host -> partner, this enemy says this line
    NEVT_COOP_ALERT,         // CoopAlertEvent        -- co-op: both ways, this enemy is fighting one of us here
    NEVT_COOP_CUTSCENE,      // CoopCutsceneEvent     -- co-op: both ways, a cutscene just started here
    NEVT_COOP_STEALTH,       // CoopStealthEvent      -- co-op: both ways, once a second: are enemies here fighting our player
    NEVT_COOP_PART,          // CoopPartEvent         -- co-op: both ways, once a second + on change: our chapter part and cutscene
    NEVT_COOP_INTERACT,      // CoopInteractEvent     -- co-op: both ways, our player used an object and the story went on
    NEVT_COOP_OBJMOVE,       // CoopObjMoveEvent      -- co-op: both ways, an object our player pushes (a dumpster) is here now
    NEVT_COOP_CUTSKIP,       // NetSid64              -- co-op: both ways, our player skipped this cutscene
    NEVT_COOP_RIDE,          // CoopRideEvent         -- co-op: both ways, 15/s while our player rides a vehicle / a rail mover moves
    NEVT_COOP_NRRUN,         // CoopNrRunEvent        -- co-op: host -> partner, twice a second in No Return: the host's run
    NEVT_COOP_SHADERS,       // CoopShadersEvent      -- co-op: both ways, once a second: shaders our game still has to build
};

// M3.140: the game's own count (the one behind its "shaders not finished" warning).
struct CoopShadersEvent { int32_t pending; int32_t total; uint8_t inGame; };   // pending -1 = not known yet

// M3.99 (cutscene step 3): a cutscene started in the sender's game. `cin` = the cinematic's
// name id (its process name, e.g. cin-nor-nora-confrontation-1), `node` = the sender's chapter
// part, pos/rot = where the sender's player stood just before it started. The receiver is
// moved there so its own game starts the same cutscene the normal way.
// interact (protocol 70): the object the sender's player could use just before the cutscene
// (get-best-nearby-interactable, within 1.5 s), 0 = none -- the receiver uses it if standing
// at the start does not start the cutscene (a door, a button)
// M3.116 (protocol 72): late = where the sender stood in its last sample before the cutscene
// (pos is ~0.4 s before; a vault or drop into the trigger is still on the ledge there)
struct CoopCutsceneEvent { NetSid64 cin; NetSid64 node; float pos[3]; float rot[4]; NetSid64 interact; float late[3]; };
static_assert(sizeof(CoopCutsceneEvent) == 64, "CoopCutsceneEvent layout");

struct CoopMusicEvent { NetSid64 playlist; };
struct CoopVoxEvent   { NetSid64 npc; NetSid64 line; };
// M3.95 shared alerts (enemies=local): an enemy is in combat with `who` in the sender's game
// (0 = the sender's own player, 1 = the receiver's player, i.e. the sender's copy of them);
// `awareness` is npc-get-awareness for that target there, passed on to npc-make-aware-of.
struct CoopAlertEvent { NetSid64 npc; uint8_t who; int32_t awareness; };
// M3.102 (protocol 67): since then only who = 0 is sent -- an enemy that fights the sender's
// OWN player. Sightings of a partner's copy never travel to the partner's game.

// M3.102 stealth status, both ways once a second (and at once when `seen` turns on).
// ownAi: the sender's enemies run their own AI (the host, or a joined player with enemies=local),
// so its game detects its player itself. seen: an enemy in the sender's game is fighting the
// sender's player right now. The receiver hides its copy of the sender from its enemies
// unless the sender is seen in its own game (only when ownAi; otherwise the old behaviour).
struct CoopStealthEvent { uint8_t ownAi; uint8_t seen; };

// M3.105 (protocol 69): where the sender is -- its chapter part (0 = none: loading / main menu)
// and the cutscene playing on its screen (0 = none). Sent once a second on real time (also
// while paused) and at once when either changes. Used by the cutscene hold: a cutscene that
// starts in a part the other player is not in yet waits (paused) until the same cutscene
// starts on the other screen.
struct CoopPartEvent { NetSid64 node; NetSid64 cin; };
static_assert(sizeof(CoopPartEvent) == 16, "CoopPartEvent layout");

// M3.112 (protocol 71): the sender's player used `obj` (a scripted door, a button: no cutscene)
// and its story part went from (node, oldTask) to newTask within 15 s. pos / rot = where the
// player stood just before. A receiver still in (node, oldTask) is moved there and uses the
// same object (interact-with).
struct CoopInteractEvent { NetSid64 obj; NetSid64 node; NetSid64 oldTask; NetSid64 newTask; float pos[3]; float rot[4]; };
static_assert(sizeof(CoopInteractEvent) == 60, "CoopInteractEvent layout");

// M3.116 (protocol 72): an object the sender's player pushes or drags (a dumpster, a cart) is at
// pos/rot now; sent ~7 times a second while it moves, final = 1 once it stopped
// M3.118 (protocol 74): home = where the object stood before this push began. Pushed objects
// spawned at run time have a different id in each game; the receiver finds its own copy by that spot.
struct CoopObjMoveEvent { NetSid64 obj; float pos[3]; float rot[4]; uint8_t final; float home[3]; };
static_assert(sizeof(CoopObjMoveEvent) == 49, "CoopObjMoveEvent layout");

// M3.120 (protocol 75): the sender's player rides on `parent` (the object it is parented to,
// e.g. Jesse's truck in the Hillcrest chase; 0 = none): its place in that object's space
// (lpos / lrot), the sender's story task, and the game's two rail movers' distances along their
// paths (the chase vehicles move on them). flags: bit0 riding, bit1 rail 0 moving, bit2 rail 1 moving
struct CoopRideEvent { NetSid64 parent; NetSid64 task; float lpos[3]; float lrot[4]; float arc[2]; uint8_t flags; };
static_assert(sizeof(CoopRideEvent) == 53, "CoopRideEvent layout");

// M3.123 (protocol 76): the host's No Return run -- rogue-get-primary-seed (a new run with the
// same seed and character has the same board, vendors and waves: NR seed test), the character
// (rogue-get-player-character) and its look, and whether the host is in the hideout
// M3.134 (protocol 78): also where the host is in the run, the encounter it picked and its waves.
//  index / depth / completed: the stats encounter-index, encounter-depth, completed-encounters.
//  field / fieldType: the picked encounter's data from the run (kNrKeys in coop.cpp; type 0 = not
//  there), skulls: its modifiers. Both only while kNrPicked.
//  mode (0 none, else kNrModes index + 1), phase, wave, countdown (seconds): the mode's manager.
constexpr int kNrFields = 8;
constexpr int kNrSkulls = 4;
constexpr uint8_t kNrInHub = 0x01, kNrPicked = 0x02, kNrRunEnded = 0x04;
constexpr uint8_t kNrPhaseNone = 0, kNrPhasePrep = 1, kNrPhaseWave = 2, kNrPhaseRecovery = 3, kNrPhaseDone = 4;
struct CoopNrRunEvent {
    uint32_t seed; uint32_t character; NetSid64 look;
    uint8_t  flags; uint8_t index; uint8_t depth; uint32_t completed;
    uint8_t  fieldType[kNrFields]; NetSid64 field[kNrFields];
    uint8_t  skullCount; NetSid64 skulls[kNrSkulls];
    uint8_t  mode; uint8_t phase; uint8_t wave; int16_t countdown;
};
static_assert(sizeof(CoopNrRunEvent) == 133, "CoopNrRunEvent layout");

// Late-join world state, sent by the host every 10 s in chunks that fit the 200 B event cap.
constexpr int kCoopSidsPerEvent = 24;       // 1 + 24 * 8 = 193 B
struct CoopSidList {
    uint8_t  count;
    NetSid64 sids[kCoopSidsPerEvent];
};

// Damage the partner's puppet took on this machine (an enemy shot it, mostly). The puppet itself
// takes none -- the amount is sent to the player it stands for, who takes it for real.
struct CoopHurtEvent {
    float    amount;
    NetSid64 attacker;   // the enemy whose bullet hit the puppet (0 = unknown: melee, explosion, ...)
};
static_assert(sizeof(CoopHurtEvent) == 12, "CoopHurtEvent layout");

// Where the host is: the story task (task-play-debug! takes graph node + task) and the host's
// position. Sent every 2 s while a partner is connected; the partner loads the task if it is
// not in it (also straight from the main menu) and then teleports next to the host.
struct CoopWhereEvent {
    NetSid64 node;           // task's parent node, e.g. SID("find-nora")
    NetSid64 task;           // task name,          e.g. SID("nor-scar-forest-combat")
    float    pos[3];
    float    rot[4];
    uint32_t life;           // +1 every time the host's player is recreated (death, checkpoint
                             // reload, restart): the partner reloads with the host when it changes
    uint8_t  difficulty;     // the host's get-difficulty; the partner plays on the same one
    uint8_t  flags;          // kCoopWhereFriendlyFire: the host's friendly-fire setting, for both
};
static_assert(sizeof(CoopWhereEvent) == 50, "CoopWhereEvent layout");
constexpr uint8_t kCoopWhereFriendlyFire = 0x01;
// M3.103: a cutscene plays on the host's screen. A partner that is joining waits for it to end
// before loading the host's task (loading a cutscene task played the whole cutscene alone).
constexpr uint8_t kCoopWhereHostInCutscene = 0x02;
// M3.123 (protocol 76): the host plays No Return (its task's world is "world-rogue"). The partner
// then never loads the host's task (task-play-debug! starts an encounter outside the run: wrong
// waves, debug loadout, no way back to the hideout -- NR1b test); it plays its own run with the
// host's seed (NEVT_COOP_NRRUN), so both boards and waves are the same.
constexpr uint8_t kCoopWhereNoReturn = 0x04;

// Co-op enemy sync. Both machines run the same chapter, so level enemies carry the same
// entity name (spawner hash) on both. Each side reports its enemies' health drops and deaths;
// the receiver applies a lower health and turns a death into a real kill of the same enemy.
struct CoopEnemyEntry {
    NetSid64 npc;            // entity name hash, e.g. SID("npc-glt-combat-forest-5")
    float    health;
    uint8_t  dead;
};
static_assert(sizeof(CoopEnemyEntry) == 13, "CoopEnemyEntry layout");
constexpr int kCoopEnemyPerEvent = 15;      // 15 * 13 = 195 B, under the 200 B event payload cap

// Host-authoritative enemy positions (unreliable, newest wins, ~15 Hz). The partner turns each
// listed enemy into a follower: its own AI is switched off and it moves to these positions.
struct CoopEnemyState {
    NetSid64 npc;            // entity name hash
    float    pos[3];
    float    yaw;            // radians around +Y
    uint8_t  flags;          // bit0 = dead on the host, bit1 = gun in hand, bit2 = fights the host's player, bit3 = in combat
};
static_assert(sizeof(CoopEnemyState) == 25, "CoopEnemyState layout");
constexpr int kMaxCoopEnemyStates = 48;     // 2 + 48 * 25 = 1202 B
struct CoopEnemiesPayload {
    uint16_t       count;
    CoopEnemyState enemies[kMaxCoopEnemyStates];
};

// Every enemy alive on the host, sent with NEVT_COOP_WHERE every 2 s. A partner that joined
// late (or walked into a trigger the host has not) reconciles against it: enemies the host
// does not have are removed, enemies only the host has are spawned from the same-named spawner.
// Co-op: the animation of an enemy reacting to a melee hit we landed, for ~2 s after the hit,
// so the partner's copy plays the same reaction (whatever weapon / move caused it). The list
// is the anim codec's RAW form (no shared dictionary); spine = spinea..neck local quats.
struct CoopEnemyAnimPayload {
    NetSid64 npc;
    uint32_t seq;            // per stream, for the receiver's anim sequence gate
    uint32_t skelId;         // the enemy's rig; the receiver's copy must match
    uint32_t sendMs;
    float    spine[20];
    float    pos[3];         // the enemy's placement on the sender (a finisher moves it next to the attacker)
    float    rot[4];
    uint16_t bits;
    uint8_t  data[kMaxAnimCmdBytes];
};
constexpr size_t kCoopEnemyAnimHeader = offsetof(CoopEnemyAnimPayload, data);
constexpr size_t kCoopEnemyAnimMaxWire = 3900;   // session buffers hold 4 KB

// Pose streaming (executions): the sender's finished joint rotations (post-anim local quats, as
// int16 x 4) plus the root joint's translation; the receiver writes them onto the sender's copy.
constexpr int kCoopPoseJoints = 160;
// Pose joint rotations on the wire (protocol 63): "smallest three" -- the largest component is
// dropped (rebuilt from unit length, made positive: q and -q are the same rotation), the other
// three go as 10 bits each in [-1/sqrt2, 1/sqrt2], plus its 2-bit index. 4 bytes a joint instead
// of 8, ~0.1 deg; the receivers' interpolation already picks the near hemisphere per joint.
inline uint32_t PackPoseQuat(const float* in)
{
    float q[4] = { in[0], in[1], in[2], in[3] };
    float len2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!(len2 > 1.0e-8f) || !std::isfinite(len2)) { q[0] = q[1] = q[2] = 0.0f; q[3] = 1.0f; len2 = 1.0f; }
    const float inv = 1.0f / std::sqrt(len2);
    int big = 0;
    for (int i = 0; i < 4; ++i) { q[i] *= inv; if (std::fabs(q[i]) > std::fabs(q[big])) big = i; }
    const float sgn = q[big] < 0.0f ? -1.0f : 1.0f;
    uint32_t out = static_cast<uint32_t>(big) << 30;
    int shift = 20;
    for (int i = 0; i < 4; ++i) {
        if (i == big) continue;
        float v = q[i] * sgn * 1.41421356f;                       // -> [-1, 1]
        v = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
        out |= static_cast<uint32_t>(std::lround((v * 0.5f + 0.5f) * 1023.0f)) << shift;
        shift -= 10;
    }
    return out;
}
inline void UnpackPoseQuat(uint32_t p, float* q)
{
    const int big = static_cast<int>(p >> 30);
    int shift = 20;
    float sum = 0.0f;
    for (int i = 0; i < 4; ++i) {
        if (i == big) continue;
        const float v = ((static_cast<float>((p >> shift) & 1023u) / 1023.0f) * 2.0f - 1.0f) * 0.70710678f;
        q[i] = v; sum += v * v;
        shift -= 10;
    }
    q[big] = std::sqrt(sum < 1.0f ? 1.0f - sum : 0.0f);
    const float len = std::sqrt(sum + q[big] * q[big]);
    if (len > 1.0e-6f) for (int i = 0; i < 4; ++i) q[i] /= len;
}

struct CoopPosePayload {
    uint32_t seq;
    uint16_t count;          // joints in q (the sender's skeleton, up to kCoopPoseJoints)
    uint16_t pad;
    uint32_t skelId;         // the sender's skeleton (CoopBonesPayload has its joint names), 0 = unknown
    float    t0[3];          // joint 0 (pelvis) translation
    uint32_t q[kCoopPoseJoints];   // PackPoseQuat (protocol 63)
};

// The victim of the sender's execution / stealth grab: its finished pose and where it is, so the
// receiver's copy of that enemy moves with the attacker instead of dropping dead at the start.
struct CoopVictimPosePayload {
    NetSid64 npc;
    uint32_t seq;
    float    pos[3];
    float    rot[4];
    uint16_t count;
    uint16_t pad;
    uint32_t skelId;         // the sender's skeleton (CoopBonesPayload has its joint names), 0 = unknown
    float    t0[3];
    uint32_t q[kCoopPoseJoints];   // PackPoseQuat (protocol 63)
};

// The joint names of a skeleton (32-bit hashes, by joint index), so a pose can be written onto a
// body with other joints: the same enemy gets a random body on each PC in No Return.
constexpr int kCoopBoneNames = 256;
struct CoopBonesPayload {
    uint32_t skelId;
    uint16_t count;
    uint16_t pad;
    uint32_t name[kCoopBoneNames];
};

// Log sharing (coop/logshare.cpp): the sender's log in byte-offset chunks, confirmed in order.
constexpr size_t kCoopLogChunkBytes = 1100;       // keeps each datagram under the 1472 B MTU
struct CoopLogChunkPayload {
    uint32_t logId;          // changes when the sender's game restarts (a new log)
    uint32_t offset;         // byte offset of data[0] in the sender's log
    uint16_t len;
    uint8_t  data[kCoopLogChunkBytes];
};
struct CoopLogAckPayload {
    uint32_t logId;
    uint32_t nextOffset;     // everything before this byte has been written on the receiver
};

struct CoopAliveEntry {
    NetSid64 npc;
    float    pos[3];
};
static_assert(sizeof(CoopAliveEntry) == 20, "CoopAliveEntry layout");
constexpr int kMaxCoopAlive = 190;          // 2 + 190 * 20 = 3802 B (session buffers hold 4 KB)
struct CoopAlivePayload {
    uint16_t       count;
    CoopAliveEntry enemies[kMaxCoopAlive];
};

struct ExecutionEvent {
    uint8_t  victimSlot;
    NetSid64 moveSID;
};
static_assert(sizeof(ExecutionEvent) == 9, "ExecutionEvent layout");

// A finisher is agreed BEFORE either machine commits to it. The attacker asks, the victim
// answers, and only an accepted request releases a puppet or starts a move. Without this both
// players could commit simultaneously and each end up holding a corpse for someone still alive
// -- reconcilable only after the fact, and only if both messages arrived.
struct ExecutionRequestEvent {
    uint8_t victimSlot;
};
static_assert(sizeof(ExecutionRequestEvent) == 1, "ExecutionRequestEvent layout");

struct ExecutionReplyEvent {
    uint8_t attackerSlot;
    uint8_t accepted;   // 0 = refused
};
static_assert(sizeof(ExecutionReplyEvent) == 2, "ExecutionReplyEvent layout");

struct AimMarkEvent {
    uint8_t markedSlot;
};
static_assert(sizeof(AimMarkEvent) == 1, "AimMarkEvent layout");

struct VoxLineEvent {
    uint8_t  speakerSlot;
    NetSid64 lineSID;
};
static_assert(sizeof(VoxLineEvent) == 9, "VoxLineEvent layout");

struct ProjectileThrowEvent {
    float    fromPos[3];
    float    toPos[3];
    float    vel[3];
    NetSid64 throwableSID;
};
static_assert(sizeof(ProjectileThrowEvent) == 44, "ProjectileThrowEvent layout");


struct MatchStateSync {
    uint8_t  timerRunning;
    float    timerRemaining;
    float    timerDuration;
    uint8_t  teamLives[2];
};
static_assert(sizeof(MatchStateSync) == 11, "MatchStateSync layout");

struct RespawnGrantEvent {
    NetSid64 spawnerSid; // which to1-spawn-point-N the host chose
    uint8_t  slot;
    uint8_t  team;
};
static_assert(sizeof(RespawnGrantEvent) == 10, "RespawnGrantEvent layout");

struct PlayerDamageEvent {
    NetSid64 weaponSID;
    NetSid64 weaponAmmoSID;
    float    damage;
    uint8_t  lethalClaim;
    uint8_t  headshot;
};
static_assert(sizeof(PlayerDamageEvent) == 22, "PlayerDamageEvent layout");

struct PlayerDeathEvent {
    NetSid64 weaponSID;
    uint8_t  headshotKill;
    uint8_t  victimSlot;
    uint8_t  killerSlot;
};
static_assert(sizeof(PlayerDeathEvent) == 11, "PlayerDeathEvent layout");

struct DoorOpenEvent {
    NetSid64 doorSid;
    NetSid64 stateSid;
};
static_assert(sizeof(DoorOpenEvent) == 16, "DoorOpenEvent layout");

constexpr int kCoopDoorsPerEvent = 12;      // 1 + 12 * 16 = 193 B (NEVT_COOP_DOORS)
struct CoopDoorList {
    uint8_t       count;
    DoorOpenEvent doors[kCoopDoorsPerEvent];
};

struct FireShotEvent {
    float ori[4];
    float org[4];
    float launchVel[3];
};
static_assert(sizeof(FireShotEvent) == 44, "FireShotEvent layout");

struct MatchOverEvent {
    int8_t winner;
};
static_assert(sizeof(MatchOverEvent) == 1, "MatchOverEvent layout");

struct PingEvent {
    uint32_t sendMs;
    uint16_t hostPingMs;
    uint8_t  reply;
};
static_assert(sizeof(PingEvent) == 7, "PingEvent layout");

struct DebuggingEvent {
    uint16_t flags;
};
static_assert(sizeof(DebuggingEvent) == 2, "DebuggingEvent layout");

constexpr int kNetProcessNameLen = 64;

struct SuspiciousProcessEvent {
    uint32_t pid;
    char     processName[kNetProcessNameLen];
};
static_assert(sizeof(SuspiciousProcessEvent) == 68, "SuspiciousProcessEvent layout");

#pragma pack(pop)
