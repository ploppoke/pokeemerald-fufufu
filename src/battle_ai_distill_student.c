// Distilled battle AI ("the student"): coverage-based evaluation, belief
// sampling, simultaneous-move matrix game solver, and resumable anytime search.
//
// Design constraints:
//   1. Value is coverage, not material: pairwise 1v1 win paths, KO thresholds
//      now and after chip, remaining answer counts, hazards, status, speed
//      control, one-time gimmick resources, and tempo.
//   2. Spend budget sideways before deeper: 1-ply exact enumeration over
//      sampled opponent belief particles first; selective 2-ply+ depth only on
//      forcing lines and small endgames.
//   3. A turn is a simultaneous-move matrix game: rows are my actions (moves +
//      switches), columns are the opponent's believed actions, cell payoffs are
//      averaged over sampled opponent sets BEFORE solving, then solved for an
//      equilibrium strategy with anytime Regret Matching (RM+) and a
//      position-dependent risk functional.
//   4. Blind by default: reads only struct AiDistillObs (built from revealed
//      facts unless trainer flags grant omniscience) and scrubs gBattleMons /
//      gAiLogicData to the believed particle state during damage calculation.
//   5. Cartridge budget: resumable AiDistill_SearchTick(budget) /
//      AiDistill_SearchBest() state machine metered in micro-slices.
//   6. Generation is a config vector: queries resolved GetConfig(B_*) rules.

#include "global.h"
#include "battle.h"
#include "battle_ai_distill.h"
#include "battle_ai_main.h"
#include "battle_ai_switch.h"
#include "battle_ai_util.h"
#include "battle_ai_record.h"
#include "battle_controllers.h"
#include "battle_main.h"
#include "battle_setup.h"
#include "battle_util.h"
#include "data.h"
#include "item.h"
#include "move.h"
#include "pokemon.h"
#include "random.h"
#include "util.h"
#include "constants/abilities.h"
#include "constants/battle.h"
#include "constants/battle_ai.h"
#include "constants/battle_move_effects.h"
#include "constants/hold_effects.h"
#include "constants/items.h"
#include "constants/moves.h"
#include "constants/species.h"
#if TESTING
#include "test/battle.h"
#endif
#include "data/ai_distill_model.h"
#define ND_MAX_ACTIONS       12
#define ND_MAX_OPP_COLS      5
#define ND_MAX_PARTICLES     4
#define ND_BELIEF_MOVES      4

// Soft orientation mixture (five roles).
enum
{
    ORIENT_SWEEPER = 0,   // converts position into KOs
    ORIENT_SETUP,         // invests a turn to raise future value (self or hazards)
    ORIENT_SWAPPER,       // controls which matchup is on the field (pivots)
    ORIENT_TECHNICAL,     // imposes status, disruption, hazard removal, speed control
    ORIENT_ANCHOR,        // denies opponent progress (walls, tanks, absorbers)
    ORIENT_COUNT
};

// Search state machine phases for AiDistill_SearchTick(budget).
enum
{
    ND_PHASE_BENCH = 0,
    ND_PHASE_PARTICLES,
    ND_PHASE_FORCING_DEPTH,
    ND_PHASE_MATRIX_SOLVE,
    ND_PHASE_ENDGAME_DUEL,
    ND_PHASE_DONE
};

// Calibrated deterministic virtual cycle costs per micro-slice (matched to
// ARM7TDMI hardware timer measurements so emulated and native host builds
// execute identical search steps at every budget tier).
#define ND_CYC_INIT            38000u
#define ND_CYC_BENCH_STEP      14000u
#define ND_CYC_PARTICLE_STEP   36000u
#define ND_CYC_FORCING_STEP    22000u
#define ND_CYC_REGRET_STEP      6000u
#define ND_CYC_DUEL_STEP       28000u

// Resolved generation ruleset vector (Constraint 6: never assume Gen 9).
struct NdRuleset
{
    u8 splitGen;        // B_PHYSICAL_SPECIAL_SPLIT
    u8 critGen;         // B_CRIT_CHANCE
    u8 paraSpeedGen;    // B_PARALYSIS_SPEED
    u8 sturdyGen;       // B_STURDY
    u8 ghostEscapeGen;  // B_GHOSTS_ESCAPE
    u8 powderGrassGen;  // B_POWDER_GRASS
    u8 pranksterDarkGen;// B_PRANKSTER_DARK_TYPES
    u8 rapidSpinSpeed;  // B_SPEED_BUFFING_RAPID_SPIN
    u8 trickRoomActive; // STATUS_FIELD_TRICK_ROOM
};

struct NdBeliefMon
{
    u16 moves[ND_BELIEF_MOVES];
    u8  prob[ND_BELIEF_MOVES];
    u8  moveCount;
    u8  knownMask;
    u16 item;
    u16 ability;
    u8  itemKnown;
    u8  abilityKnown;
    u16 stats[5]; // believed Atk, Def, Spe, SpA, SpD
    u8  orient[ORIENT_COUNT];
    u8  weight;   // particle weight (sum across particles = 256)
};

struct NdAction
{
    u8  kind;     // 0 = move, 1 = switch
    u8  slot;     // move slot 0..3
    u8  target;   // target battlerId
    u8  bench;    // party index 0..5 for switch
    u16 move;     // move ID (MOVE_NONE for switch)
};

struct NdBenchEval
{
    u8  valid;
    u8  isAce;
    u8  wins1v1;
    u8  fasterThanFoe;
    u8  hkoOut;
    u8  hkoIn;
    u16 hpAfterHazards;
    u16 maxHp;
    u16 hazardDmg;
    u16 bestDmgOut;
    u16 bestDmgIn;
    s16 matchupScore;
};

struct NdSearchState
{
    u8  initialized;
    u8  battler;
    u8  primaryFoe;
    u8  phase;
    u8  subIndex;
    u8  subIndex2;
    u64 flags;
    struct NdRuleset rules;
    struct AiDistillObs obs;
    struct NdBeliefMon myOrient;

    // Coverage & bench table
    struct NdBenchEval bench[AI_DISTILL_PARTY_SIZE];
    s16 activeMatchupScore;
    s16 myTeamCoverage;     // 0..100
    s16 theirTeamCoverage;  // 0..100
    s8  myAnswersToActive;
    s8  theirAnswersToActive;
    u8  activeWins1v1;
    u8  activeIsSoleAnswer;
    u8  activeHkoOut;
    u8  activeMinHkoOut;
    u8  activeHkoIn;

    // Candidate actions
    u8  nMy;
    u8  nSwitch;
    struct NdAction myActions[ND_MAX_ACTIONS];

    // Sampled opponent belief particles (up to 4)
    u8  nParticlesTarget;
    u8  nParticlesDone;
    u8  nOppCols;
    u16 weightAccum;
    struct NdBeliefMon particles[ND_MAX_PARTICLES];
    u16 oppColDmgToActive[ND_MAX_PARTICLES][ND_MAX_OPP_COLS];
    u16 oppColMove[ND_MAX_PARTICLES][ND_MAX_OPP_COLS];
    s8  oppColPriority[ND_MAX_PARTICLES][ND_MAX_OPP_COLS];

    // Simultaneous-move payoff matrix M[i][j] (accumulated over belief particles)
    s32 payoffAccum[ND_MAX_ACTIONS][ND_MAX_OPP_COLS];
    s16 payoff[ND_MAX_ACTIONS][ND_MAX_OPP_COLS];
    u8  dominated[ND_MAX_ACTIONS];

    // Regret matching (RM+) equilibrium solver state
    u32 regretMy[ND_MAX_ACTIONS];
    u32 regretOpp[ND_MAX_OPP_COLS];
    u16 sigmaMy[ND_MAX_ACTIONS];
    u16 sigmaOpp[ND_MAX_OPP_COLS];
    u32 sumSigmaMy[ND_MAX_ACTIONS];
    u32 sumSigmaOpp[ND_MAX_OPP_COLS];
    u16 oppPrior[ND_MAX_OPP_COLS];

    // Anytime best answer & scores
    u8  bestActionIdx;
    s32 actionScore[ND_MAX_ACTIONS];
    u8  mixProb[ND_MAX_ACTIONS]; // sums to 255

    // Telemetry
    struct AiDistillSearchStats stats;
};

static EWRAM_DATA struct NdSearchState sSearch;
static EWRAM_DATA s16 sFeatures[AI_DISTILL_NUM_FEATURES];
static EWRAM_DATA u32 sTotalLeakChecks;
static EWRAM_DATA u32 sTotalLeakFailures;

// ---------------------------------------------------------------------------
// Hardware timer & ruleset helpers
// ---------------------------------------------------------------------------

static inline u32 NdReadHwCycles(void)
{
    u16 hi1 = REG_TM3CNT_L;
    u16 lo  = REG_TM2CNT_L;
    u16 hi2 = REG_TM3CNT_L;
    if (hi1 != hi2)
        lo = REG_TM2CNT_L;
    return (u32)lo | ((u32)hi2 << 16);
}

static void NdLoadRuleset(struct NdRuleset *r)
{
    r->splitGen = GetConfig(B_PHYSICAL_SPECIAL_SPLIT);
    r->critGen = GetConfig(B_CRIT_CHANCE);
    r->paraSpeedGen = GetConfig(B_PARALYSIS_SPEED);
    r->sturdyGen = GetConfig(B_STURDY);
    r->ghostEscapeGen = GetConfig(B_GHOSTS_ESCAPE);
    r->powderGrassGen = GetConfig(B_POWDER_GRASS);
    r->pranksterDarkGen = GetConfig(B_PRANKSTER_DARK_TYPES);
    r->rapidSpinSpeed = GetConfig(B_SPEED_BUFFING_RAPID_SPIN);
    r->trickRoomActive = (gFieldStatuses & STATUS_FIELD_TRICK_ROOM) != 0;
}

static s32 NdEffectValue(enum BattleMoveEffects effect)
{
    if ((u32)effect < AI_DISTILL_EFFECT_COUNT)
        return gAiDistillEffectValue[effect];
    return 0;
}

static s32 NdScore(const s16 *f)
{
    s32 v = 0;
    u32 i;
    for (i = 0; i < AI_DISTILL_NUM_FEATURES; i++)
        v += (s32)gAiDistillWeights[i] * (s32)f[i];
    return v >> 8;
}

static u32 NdApplyStatStage(u32 stat, s8 stage)
{
    static const u8 sNum[13] = { 2, 2, 2, 2, 2, 2, 2, 3, 4, 5, 6, 7, 8 };
    static const u8 sDen[13] = { 8, 7, 6, 5, 4, 3, 2, 2, 2, 2, 2, 2, 2 };
    s32 idx = (s32)stage;
    if (idx < 0)
        idx = 0;
    if (idx > 12)
        idx = 12;
    return (stat * sNum[idx]) / sDen[idx];
}

static u32 NdEffectiveSpeed(const struct AiDistillObs *obs, u8 battler, u16 rawSpeed, enum Ability ab, enum Item item)
{
    u32 spd = NdApplyStatStage(rawSpeed, obs->mons[battler].boosts[2]);
    u8 side = GetBattlerSide(battler) == B_SIDE_PLAYER ? 0 : 1;
    u16 status1 = obs->mons[battler].status1;

    if ((status1 & STATUS1_PARALYSIS) && ab != ABILITY_QUICK_FEET)
    {
        if (sSearch.rules.paraSpeedGen >= GEN_7)
            spd /= 2;
        else
            spd /= 4;
    }
    if (obs->sideStatus[side] & SIDE_STATUS_TAILWIND)
        spd *= 2;
    if ((obs->weather & B_WEATHER_RAIN) && ab == ABILITY_SWIFT_SWIM)
        spd *= 2;
    if ((obs->weather & B_WEATHER_SUN) && ab == ABILITY_CHLOROPHYLL)
        spd *= 2;
    if ((obs->weather & B_WEATHER_SANDSTORM) && ab == ABILITY_SAND_RUSH)
        spd *= 2;
    if ((obs->weather & (B_WEATHER_HAIL | B_WEATHER_SNOW)) && ab == ABILITY_SLUSH_RUSH)
        spd *= 2;
    if (item != ITEM_NONE && GetItemHoldEffect(item) == HOLD_EFFECT_CHOICE_SCARF)
        spd = (spd * 3) / 2;
    return spd > 0 ? spd : 1;
}

static bool32 NdStrikesFirst(s32 myPri, u32 mySpd, s32 foePri, u32 foeSpd)
{
    if (myPri != foePri)
        return myPri > foePri;
    if (sSearch.rules.trickRoomActive)
        return mySpd <= foeSpd;
    return mySpd >= foeSpd;
}

static u32 NdHitsToKO(s32 dmg, s32 hp)
{
    if (hp <= 0)
        return 1;
    if (dmg <= 0)
        return 9;
    if (dmg >= hp)
        return 1;
    return min(8u, (u32)((hp + dmg - 1) / dmg));
}

// Type effectiveness helper for arbitrary (moveType, defType1, defType2, defAbility).
static u32 NdTypeEffectivenessPct(enum Type atkType, enum Type defType1, enum Type defType2, enum Ability defAb)
{
    u32 pct = 100;
    uq4_12_t m1, m2;

    if (defAb == ABILITY_LEVITATE && atkType == TYPE_GROUND)
        return 0;
    if ((defAb == ABILITY_VOLT_ABSORB || defAb == ABILITY_LIGHTNING_ROD || defAb == ABILITY_MOTOR_DRIVE) && atkType == TYPE_ELECTRIC)
        return 0;
    if ((defAb == ABILITY_WATER_ABSORB || defAb == ABILITY_STORM_DRAIN || defAb == ABILITY_DRY_SKIN) && atkType == TYPE_WATER)
        return 0;
    if ((defAb == ABILITY_FLASH_FIRE || defAb == ABILITY_WELL_BAKED_BODY) && atkType == TYPE_FIRE)
        return 0;
    if (defAb == ABILITY_SAP_SIPPER && atkType == TYPE_GRASS)
        return 0;
    if (defAb == ABILITY_EARTH_EATER && atkType == TYPE_GROUND)
        return 0;

    m1 = gTypeEffectivenessTable[atkType][defType1];
    pct = (pct * m1) / UQ_4_12(1.0);
    if (defType2 != defType1 && defType2 != TYPE_NONE && defType2 != TYPE_MYSTERY)
    {
        m2 = gTypeEffectivenessTable[atkType][defType2];
        pct = (pct * m2) / UQ_4_12(1.0);
    }
    if (defAb == ABILITY_WONDER_GUARD && pct <= 100)
        return 0;
    if (defAb == ABILITY_THICK_FAT && (atkType == TYPE_FIRE || atkType == TYPE_ICE))
        pct /= 2;
    return pct;
}

// Fast damage estimator for bench mon vs opponent mon without mutating gBattleMons.
static u16 NdFastMoveDamage(u16 move, u8 atkLevel, u16 atkStat, u16 spaStat,
                            enum Type atkT1, enum Type atkT2, enum Ability atkAb,
                            u16 defStat, u16 spdStat,
                            enum Type defT1, enum Type defT2, enum Ability defAb)
{
    const struct MoveInfo *info;
    u32 power, a, d, baseDmg, effPct;
    enum Type mvType;

    if (move == MOVE_NONE || move >= MOVES_COUNT_ALL)
        return 0;
    info = &gMovesInfo[move];
    if (info->category == DAMAGE_CATEGORY_STATUS)
        return 0;
    if (info->effect == EFFECT_LEVEL_DAMAGE)
        return NdTypeEffectivenessPct(info->type, defT1, defT2, defAb) == 0 ? 0 : atkLevel;
    if (info->effect == EFFECT_FIXED_PERCENT_DAMAGE)
        return 45;
    power = info->power;
    if (power == 0)
        power = 60;
    mvType = info->type;
    effPct = NdTypeEffectivenessPct(mvType, defT1, defT2, defAb);
    if (effPct == 0)
        return 0;

    if (info->category == DAMAGE_CATEGORY_PHYSICAL)
    {
        a = atkStat;
        d = max(1u, (u32)defStat);
        if (atkAb == ABILITY_HUGE_POWER || atkAb == ABILITY_PURE_POWER)
            a *= 2;
    }
    else
    {
        a = spaStat;
        d = max(1u, (u32)spdStat);
    }

    baseDmg = (((2u * atkLevel / 5u + 2u) * power * a) / d) / 50u + 2u;
    if (mvType == atkT1 || mvType == atkT2)
        baseDmg = (atkAb == ABILITY_ADAPTABILITY) ? (baseDmg * 2u) : (baseDmg * 3u / 2u);
    baseDmg = (baseDmg * effPct) / 100u;
    // Median roll (92%)
    baseDmg = (baseDmg * 92u) / 100u;
    return (u16)min(2000u, max(1u, baseDmg));
}

// Computes entry hazard damage when switching into `side`.
static u16 NdSwitchinHazardDamage(u8 side, u16 maxHp, enum Type t1, enum Type t2, enum Ability ab, enum Item item)
{
    u32 dmg = 0;
    bool32 grounded;

    if (ab == ABILITY_MAGIC_GUARD)
        return 0;
    if (item != ITEM_NONE && GetItemHoldEffect(item) == HOLD_EFFECT_HEAVY_DUTY_BOOTS)
        return 0;

    if (IsHazardOnSide(side, HAZARDS_STEALTH_ROCK))
    {
        u32 eff = NdTypeEffectivenessPct(TYPE_ROCK, t1, t2, ABILITY_NONE);
        dmg += (maxHp * eff) / 800u;
    }
    grounded = (t1 != TYPE_FLYING && t2 != TYPE_FLYING && ab != ABILITY_LEVITATE
             && (item == ITEM_NONE || GetItemHoldEffect(item) != HOLD_EFFECT_AIR_BALLOON));
    if (grounded && IsHazardOnSide(side, HAZARDS_SPIKES))
    {
        u8 layers = gSideTimers[side].spikesAmount;
        if (layers == 1)
            dmg += maxHp / 8u;
        else if (layers == 2)
            dmg += maxHp / 6u;
        else if (layers >= 3)
            dmg += maxHp / 4u;
    }
    return (u16)min((u32)maxHp, dmg);
}

// ---------------------------------------------------------------------------
// Orientations & Belief Priors (5 roles: SWEEPER, SETUP, SWAPPER, TECHNICAL, ANCHOR)
// ---------------------------------------------------------------------------

static void NdOrientFromSet(u8 *orient, const u16 *moves, u8 count, const u16 *stats, u16 foeSpeed, u16 item, u16 ability)
{
    u32 i;
    u32 sweep = 1, setup = 0, swap = 0, tech = 0, anchor = 0;
    u32 bulkScore = (u32)stats[1] + (u32)stats[4];
    u32 offScore = max(stats[0], stats[3]);

    for (i = 0; i < count; i++)
    {
        enum BattleMoveEffects effect;
        const struct MoveInfo *info;

        if (moves[i] == MOVE_NONE || moves[i] >= MOVES_COUNT_ALL)
            continue;
        effect = GetMoveEffect(moves[i]);
        info = &gMovesInfo[moves[i]];

        switch (effect)
        {
        case EFFECT_STAT_CHANGE:
        case EFFECT_GROWTH:
        case EFFECT_CURSE:
        case EFFECT_AUTOTOMIZE:
        case EFFECT_NO_RETREAT:
        case EFFECT_CLANGOROUS_SOUL:
        case EFFECT_TAKE_HEART:
        case EFFECT_BELLY_DRUM:
        case EFFECT_TIDY_UP:
            if (info->target == TARGET_USER || info->power == 0)
                setup += 4;
            else
                sweep += 2;
            break;
        case EFFECT_STEALTH_ROCK:
        case EFFECT_SPIKES:
        case EFFECT_TOXIC_SPIKES:
        case EFFECT_STICKY_WEB:
        case EFFECT_REFLECT:
        case EFFECT_LIGHT_SCREEN:
        case EFFECT_AURORA_VEIL:
        case EFFECT_TAILWIND:
        case EFFECT_TRICK_ROOM:
            setup += 3;
            tech += 2;
            break;
        case EFFECT_HIT_ESCAPE:
        case EFFECT_BATON_PASS:
        case EFFECT_PARTING_SHOT:
        case EFFECT_SHED_TAIL:
        case EFFECT_TELEPORT:
        case EFFECT_WEATHER_AND_SWITCH:
            swap += 5;
            break;
        case EFFECT_RESTORE_HP:
        case EFFECT_SOFTBOILED:
        case EFFECT_ROOST:
        case EFFECT_SYNTHESIS:
        case EFFECT_MORNING_SUN:
        case EFFECT_MOONLIGHT:
        case EFFECT_SHORE_UP:
        case EFFECT_STRENGTH_SAP:
        case EFFECT_REST:
        case EFFECT_WISH:
            anchor += 4;
            tech += 1;
            break;
        case EFFECT_PROTECT:
        case EFFECT_LEECH_SEED:
        case EFFECT_TAUNT:
        case EFFECT_ENCORE:
        case EFFECT_NON_VOLATILE_STATUS:
        case EFFECT_YAWN:
        case EFFECT_DARK_VOID:
        case EFFECT_KNOCK_OFF:
        case EFFECT_RAPID_SPIN:
        case EFFECT_DEFOG:
        case EFFECT_HAZE:
        case EFFECT_ROAR:
            tech += 3;
            break;
        default:
            if (info->power >= 65)
                sweep += 3;
            else if (info->power > 0)
                sweep += 1;
            break;
        }
    }

    if (stats[2] >= foeSpeed && foeSpeed > 0)
        sweep += 3;
    if (bulkScore > offScore * 2)
        anchor += 3;
    if (ability == ABILITY_REGENERATOR || ability == ABILITY_INTIMIDATE || ability == ABILITY_NATURAL_CURE)
        swap += 2;
    if (ability == ABILITY_UNAWARE || ability == ABILITY_MAGIC_GUARD || ability == ABILITY_MULTISCALE)
        anchor += 3;
    if (item != ITEM_NONE)
    {
        enum HoldEffect he = GetItemHoldEffect(item);
        if (he == HOLD_EFFECT_CHOICE_BAND || he == HOLD_EFFECT_CHOICE_SPECS || he == HOLD_EFFECT_CHOICE_SCARF || he == HOLD_EFFECT_LIFE_ORB)
            sweep += 3;
        else if (he == HOLD_EFFECT_LEFTOVERS || he == HOLD_EFFECT_BLACK_SLUDGE || he == HOLD_EFFECT_EVIOLITE)
            anchor += 2;
        else if (he == HOLD_EFFECT_HEAVY_DUTY_BOOTS)
            swap += 2;
    }

    orient[ORIENT_SWEEPER]   = (u8)min(255u, sweep * 24u);
    orient[ORIENT_SETUP]     = (u8)min(255u, setup * 32u);
    orient[ORIENT_SWAPPER]   = (u8)min(255u, swap * 36u);
    orient[ORIENT_TECHNICAL] = (u8)min(255u, tech * 28u);
    orient[ORIENT_ANCHOR]    = (u8)min(255u, anchor * 30u);
}

static u32 NdMovePriorWeight(enum Move move, enum Species species, u8 particleKind, enum Type myT1, enum Type myT2, enum Ability myAb)
{
    const struct MoveInfo *info;
    u32 w;
    bool32 isStab;

    if (move == MOVE_NONE || move >= MOVES_COUNT_ALL)
        return 0;
    info = &gMovesInfo[move];
    if (IsExplosionMove(move) || info->effect == EFFECT_FOCUS_PUNCH || info->effect == EFFECT_LAST_RESORT
     || info->effect == EFFECT_DREAM_EATER || info->effect == EFFECT_BELCH || info->effect == EFFECT_SPIT_UP
     || info->effect == EFFECT_BIDE || info->effect == EFFECT_OHKO || info->effect == EFFECT_FUTURE_SIGHT
     || info->effect == EFFECT_TWO_TURNS_ATTACK || info->effect == EFFECT_SEMI_INVULNERABLE
     || info->effect == EFFECT_FINAL_GAMBIT || info->effect == EFFECT_MEMENTO
     || MoveHasAdditionalEffectSelf(move, MOVE_EFFECT_RECHARGE))
        return 2;
    isStab = (gSpeciesInfo[species].types[0] == info->type || gSpeciesInfo[species].types[1] == info->type);
    w = 10 + min(90u, (u32)info->power) / 3;
    if (isStab && info->power > 0)
        w += w / 2;

    if (particleKind == 0) // Sweeper / Offensive
    {
        if (info->power >= 70 && info->power <= 100)
            w += 25;
        if (info->priority > 0 && info->power > 0)
            w += 18;
    }
    else if (particleKind == 1) // Technical / Setup
    {
        if (info->category == DAMAGE_CATEGORY_STATUS)
        {
            s32 ev = NdEffectValue(info->effect);
            w = (ev > 0) ? (u32)(30 + ev) : 4;
        }
    }
    else if (particleKind == 2) // Bulky / Anchor
    {
        if (info->effect == EFFECT_RESTORE_HP || info->effect == EFFECT_ROOST || info->effect == EFFECT_PROTECT
         || info->effect == EFFECT_LEECH_SEED || info->effect == EFFECT_NON_VOLATILE_STATUS
         || info->effect == EFFECT_HIT_ESCAPE || info->effect == EFFECT_PARTING_SHOT)
            w += 40;
    }
    else if (particleKind == 3) // Anti-active Coverage
    {
        if (info->power > 0)
        {
            u32 eff = NdTypeEffectivenessPct(info->type, myT1, myT2, myAb);
            w = (w * eff) / 100u;
            if (eff >= 200)
                w += 40;
        }
    }
    return w;
}

static void NdInsertMoveCandidate(u16 *best, u32 *bestW, u32 cap, u16 move, u32 w)
{
    u32 j, k;
    if (move == MOVE_NONE || w == 0)
        return;
    for (j = 0; j < cap; j++)
    {
        if (best[j] == move)
            return;
    }
    for (j = 0; j < cap; j++)
    {
        if (w > bestW[j])
        {
            for (k = cap - 1; k > j; k--)
            {
                bestW[k] = bestW[k - 1];
                best[k] = best[k - 1];
            }
            bestW[j] = w;
            best[j] = move;
            return;
        }
    }
}

// Builds belief particle `pIdx` (0..3) for opposing `foe` from observation & tree priors.
static void NdBuildBeliefParticle(struct NdBeliefMon *b, u8 foe, u8 me, u8 pIdx)
{
    static const u8 sParticleWeights[ND_MAX_PARTICLES] = { 104, 64, 48, 40 }; // sum = 256
    static const u8 sParticleSpreads[ND_MAX_PARTICLES] = { 1, 0, 2, 1 };
    const struct AiDistillMonObs *foeObs = &sSearch.obs.mons[foe];
    const struct AiDistillMonObs *myObs = &sSearch.obs.mons[me];
    enum Species species = foeObs->species;
    u8 level = (u8)(foeObs->level > 0 ? foeObs->level : 50);
    bool32 knowAll = (sSearch.flags & AI_FLAG_OMNISCIENT) != 0;
    u16 best[ND_BELIEF_MOVES];
    u32 bestW[ND_BELIEF_MOVES];
    const struct LevelUpMove *lu;
    const u16 *teach;
    u32 i;

    memset(b, 0, sizeof(*b));
    b->weight = knowAll ? 255 : sParticleWeights[pIdx];
    b->item = foeObs->item;
    b->itemKnown = foeObs->itemKnown;
    b->ability = foeObs->ability;
    b->abilityKnown = foeObs->abilityKnown;

    // Believed stats
    if (knowAll)
    {
        for (i = 0; i < 5; i++)
            b->stats[i] = foeObs->stats[i];
    }
    else
    {
        u8 spread = sParticleSpreads[pIdx];
        for (i = 0; i < 5; i++)
            b->stats[i] = AiDistill_EstimateCanonicalStat(species, level, (u8)i, spread);
    }

    // Believed ability
    if (!b->abilityKnown && species != SPECIES_NONE && species < NUM_SPECIES)
    {
        enum Ability a0 = GetSpeciesAbility(species, 0);
        enum Ability a1 = GetSpeciesAbility(species, 1);
        enum Ability a2 = GetSpeciesAbility(species, 2);
        enum Ability bestAb = a0;
        enum Ability secondAb = (a1 != ABILITY_NONE && a1 != a0) ? a1 : ((a2 != ABILITY_NONE && a2 != a0) ? a2 : a0);

        if (a1 != ABILITY_NONE && gAbilitiesInfo[a1].aiRating > gAbilitiesInfo[bestAb].aiRating)
        {
            secondAb = bestAb;
            bestAb = a1;
        }
        if (a2 != ABILITY_NONE && gAbilitiesInfo[a2].aiRating > gAbilitiesInfo[bestAb].aiRating)
        {
            secondAb = bestAb;
            bestAb = a2;
        }
        b->ability = (pIdx == 1 && secondAb != ABILITY_NONE) ? secondAb : bestAb;
    }

    // Believed item prior when unrevealed
    if (!b->itemKnown)
    {
        if (pIdx == 2)
            b->item = ITEM_LEFTOVERS;
        else
            b->item = ITEM_NONE;
    }

    // Revealed moves always come first
    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        if (foeObs->moveIds[i] != MOVE_NONE && b->moveCount < ND_BELIEF_MOVES)
        {
            b->moves[b->moveCount] = foeObs->moveIds[i];
            b->prob[b->moveCount] = 220;
            b->knownMask |= (u8)(1u << b->moveCount);
            b->moveCount++;
        }
    }

    if (!knowAll && b->moveCount < ND_BELIEF_MOVES && species != SPECIES_NONE && species < NUM_SPECIES)
    {
        for (i = 0; i < ND_BELIEF_MOVES; i++)
        {
            best[i] = MOVE_NONE;
            bestW[i] = 0;
        }
        for (i = 0; i < b->moveCount; i++)
        {
            best[i] = b->moves[i];
            bestW[i] = 0xFFFF; // lock revealed moves at top
        }

        lu = GetSpeciesLevelUpLearnset(species);
        if (lu != NULL)
        {
            for (i = 0; i < 128 && lu[i].move != 0xFFFF && lu[i].move != MOVE_NONE; i++)
            {
                if (lu[i].level > level)
                    continue;
                NdInsertMoveCandidate(best, bestW, ND_BELIEF_MOVES, lu[i].move,
                    NdMovePriorWeight(lu[i].move, species, pIdx, myObs->types[0], myObs->types[1], myObs->ability));
            }
        }
        teach = GetSpeciesTeachableLearnset(species);
        if (teach != NULL)
        {
            for (i = 0; i < 256 && teach[i] != 0xFFFF && teach[i] != MOVE_NONE; i++)
            {
                u32 w = NdMovePriorWeight(teach[i], species, pIdx, myObs->types[0], myObs->types[1], myObs->ability);
                if (w > 2)
                    NdInsertMoveCandidate(best, bestW, ND_BELIEF_MOVES, teach[i], w - 2);
            }
        }

        b->moveCount = 0;
        for (i = 0; i < ND_BELIEF_MOVES; i++)
        {
            if (best[i] != MOVE_NONE)
            {
                b->moves[b->moveCount] = best[i];
                b->prob[b->moveCount] = (bestW[i] == 0xFFFF) ? 220 : (u8)(180 / max(1u, (u32)ND_BELIEF_MOVES));
                b->moveCount++;
            }
        }
    }

    NdOrientFromSet(b->orient, b->moves, b->moveCount, b->stats, myObs->stats[2], b->item, b->ability);
}

// Computes exact engine damage from `atk` to `def` under `particle` belief for `foe`,
// scrubbing `gBattleMons[foe]` and `gAiLogicData` and restoring `gRngValue` so zero
// hidden opponent fields or RNG state leak.
static s32 NdDamageUnderBelief(u16 move, enum BattlerId atk, enum BattlerId def,
                               enum BattlerId foe, const struct NdBeliefMon *foeParticle)
{
    struct BattlePokemon savedFoe;
    enum Ability savedAb;
    enum Item savedItem;
    enum HoldEffect savedHe;
    struct Sfc32State savedRng;
    struct AiCalcValues calc;
    struct SimulatedDamage dmg;
    s32 result;

    if (move == MOVE_NONE || move >= MOVES_COUNT_ALL)
        return 0;
    if (gMovesInfo[move].category == DAMAGE_CATEGORY_STATUS)
        return 0;

    savedFoe = gBattleMons[foe];
    savedAb = gAiLogicData->abilities[foe];
    savedItem = gAiLogicData->items[foe];
    savedHe = gAiLogicData->holdEffects[foe];
    savedRng = gRngValue;

    gBattleMons[foe].attack    = foeParticle->stats[0];
    gBattleMons[foe].defense   = foeParticle->stats[1];
    gBattleMons[foe].speed     = foeParticle->stats[2];
    gBattleMons[foe].spAttack  = foeParticle->stats[3];
    gBattleMons[foe].spDefense = foeParticle->stats[4];
    gBattleMons[foe].ability   = foeParticle->ability;
    gBattleMons[foe].item      = foeParticle->item;
    gAiLogicData->abilities[foe]   = foeParticle->ability;
    gAiLogicData->items[foe]       = foeParticle->item;
    gAiLogicData->holdEffects[foe] = (foeParticle->item != ITEM_NONE) ? GetItemHoldEffect(foeParticle->item) : HOLD_EFFECT_NONE;

    memset(&calc, 0, sizeof(calc));
    calc.move = move;
    calc.weather = sSearch.obs.weather;
    calc.terrain = sSearch.obs.terrain;
    dmg = AI_CalcDamage(&calc, atk, def);

    if (sSearch.flags & AI_FLAG_RISKY)
        result = (atk == foe) ? dmg.minimum : dmg.maximum;
    else if (sSearch.flags & AI_FLAG_CONSERVATIVE)
        result = (atk == foe) ? dmg.maximum : dmg.minimum;
    else
        result = dmg.median;

    if (atk == foe && result > 0)
    {
        enum BattleMoveEffects ef = GetMoveEffect(move);
        u32 acc = GetMoveAccuracy(move);
        if (ef == EFFECT_OHKO)
            acc = 25;
        else if (ef == EFFECT_TWO_TURNS_ATTACK || ef == EFFECT_SEMI_INVULNERABLE || ef == EFFECT_FUTURE_SIGHT || ef == EFFECT_BIDE)
            acc = 50;
        else if (acc == 0 || acc > 100)
            acc = 100;
        result = (result * (s32)acc) / 100;
    }
    gBattleMons[foe] = savedFoe;
    gAiLogicData->abilities[foe] = savedAb;
    gAiLogicData->items[foe] = savedItem;
    gAiLogicData->holdEffects[foe] = savedHe;
    gRngValue = savedRng;

    return result;
}

// ---------------------------------------------------------------------------
// Coverage & Bench Matchup Evaluation (Phase 0)
// ---------------------------------------------------------------------------

static void NdEvalBenchCandidate(u8 slot)
{
    u8 me = sSearch.battler;
    u8 foe = sSearch.primaryFoe;
    const struct AiDistillMonObs *foeObs = &sSearch.obs.mons[foe];
    const struct NdBeliefMon *foeBel = &sSearch.particles[0];
    struct Pokemon *party = GetBattlerParty(me);
    struct Pokemon *mon = &party[slot];
    struct NdBenchEval *be = &sSearch.bench[slot];
    u16 species, hp, maxHp, atk, def, spe, spa, spd, item;
    enum Ability ab;
    enum Type t1, t2;
    u8 level;
    u8 mySide = GetBattlerSide(me) == B_SIDE_PLAYER ? 0 : 1;
    u32 m, myEffSpd, foeEffSpd;
    u16 bestOut = 0, bestIn = 0;

    memset(be, 0, sizeof(*be));
    species = GetMonData(mon, MON_DATA_SPECIES);
    hp = GetMonData(mon, MON_DATA_HP);
    maxHp = max(1u, GetMonData(mon, MON_DATA_MAX_HP));
    if (species == SPECIES_NONE || hp == 0 || !IsValidForBattle(mon))
        return;

    be->valid = 1;
    be->isAce = IsAceMon(me, slot) ? 1 : 0;
    be->maxHp = maxHp;

    level = (u8)GetMonData(mon, MON_DATA_LEVEL);
    atk = (u16)GetMonData(mon, MON_DATA_ATK);
    def = (u16)GetMonData(mon, MON_DATA_DEF);
    spe = (u16)GetMonData(mon, MON_DATA_SPEED);
    spa = (u16)GetMonData(mon, MON_DATA_SPATK);
    spd = (u16)GetMonData(mon, MON_DATA_SPDEF);
    item = (u16)GetMonData(mon, MON_DATA_HELD_ITEM);
    ab = GetMonAbility(mon);
#if TESTING
    if (gTestRunnerEnabled)
    {
        enum BattleTrainer tr = !IsPartnerMonFromSameTrainer(me) ? me : GetBattlerSide(me);
        enum Ability forced = TestRunner_Battle_GetForcedAbility(tr, slot);
        if (forced != ABILITY_NONE)
            ab = forced;
    }
#endif
    t1 = gSpeciesInfo[species].types[0];
    t2 = gSpeciesInfo[species].types[1];

    be->hazardDmg = NdSwitchinHazardDamage(mySide, maxHp, t1, t2, ab, item);
    if (be->hazardDmg >= hp)
    {
        be->hpAfterHazards = 0;
        be->hkoIn = 1;
        be->hkoOut = 9;
        be->matchupScore = -200;
        return;
    }
    be->hpAfterHazards = hp - be->hazardDmg;

    myEffSpd = NdEffectiveSpeed(&sSearch.obs, me, spe, ab, item);
    // Sticky Web speed drop on switch-in
    if (IsHazardOnSide(mySide, HAZARDS_STICKY_WEB)
     && t1 != TYPE_FLYING && t2 != TYPE_FLYING && ab != ABILITY_LEVITATE && ab != ABILITY_CLEAR_BODY
     && (item == ITEM_NONE || GetItemHoldEffect(item) != HOLD_EFFECT_HEAVY_DUTY_BOOTS))
        myEffSpd = (myEffSpd * 2) / 3;

    foeEffSpd = NdEffectiveSpeed(&sSearch.obs, foe, foeBel->stats[2], foeBel->ability, foeBel->item);
    be->fasterThanFoe = NdStrikesFirst(0, myEffSpd, 0, foeEffSpd) ? 1 : 0;

    // Best outgoing move from bench mon to active opponent
    for (m = 0; m < MAX_MON_MOVES; m++)
    {
        u16 mv = (u16)GetMonData(mon, MON_DATA_MOVE1 + m);
        u8 pp = (u8)GetMonData(mon, MON_DATA_PP1 + m);
        u16 d;
        if (mv == MOVE_NONE || pp == 0)
            continue;
        d = NdFastMoveDamage(mv, level, atk, spa, t1, t2, ab,
                             (u16)NdApplyStatStage(foeBel->stats[1], foeObs->boosts[1]),
                             (u16)NdApplyStatStage(foeBel->stats[4], foeObs->boosts[4]),
                             foeObs->types[0], foeObs->types[1], foeBel->ability);
        if (d > bestOut)
            bestOut = d;
    }

    // Best incoming move from opponent belief to bench mon
    for (m = 0; m < foeBel->moveCount; m++)
    {
        u16 mv = foeBel->moves[m];
        u16 foeAtk = (u16)NdApplyStatStage(foeBel->stats[0], foeObs->boosts[0]);
        u16 foeSpa = (u16)NdApplyStatStage(foeBel->stats[3], foeObs->boosts[3]);
        u16 d;
        if (ab == ABILITY_INTIMIDATE && foeBel->ability != ABILITY_CLEAR_BODY && foeBel->ability != ABILITY_DEFIANT && foeBel->ability != ABILITY_INNER_FOCUS && foeBel->ability != ABILITY_SCRAPPY)
            foeAtk = (foeAtk * 2) / 3;
        d = NdFastMoveDamage(mv, (u8)foeObs->level, foeAtk, foeSpa,
                             foeObs->types[0], foeObs->types[1], foeBel->ability,
                             def, spd, t1, t2, ab);
        if (d > bestIn)
            bestIn = d;
    }
    if (bestIn == 0 && foeBel->moveCount == 0)
    {
        // Type matchup fallback if opponent has no believed moves yet
        u32 eff1 = NdTypeEffectivenessPct(foeObs->types[0], t1, t2, ab);
        u32 eff2 = NdTypeEffectivenessPct(foeObs->types[1], t1, t2, ab);
        bestIn = (u16)((maxHp * max(eff1, eff2)) / 300u);
    }

    be->bestDmgOut = bestOut;
    be->bestDmgIn = bestIn;
    be->hkoOut = (u8)NdHitsToKO(bestOut, foeObs->hp);
    be->hkoIn  = (u8)NdHitsToKO(bestIn, be->hpAfterHazards);

    // On a mid-battle switch, bench mon absorbs 1 hit on entry before attacking on Turn 2:
    if (be->hkoIn > be->hkoOut + 1 || (be->hkoIn == be->hkoOut + 1 && be->fasterThanFoe))
        be->wins1v1 = 1;

    {
        s32 outPct = foeObs->hp > 0 ? min(130, (s32)bestOut * 100 / (s32)foeObs->hp) : 0;
        s32 inPct  = be->hpAfterHazards > 0 ? min(150, (s32)bestIn * 100 / (s32)be->hpAfterHazards) : 150;
        s32 hazPct = (s32)be->hazardDmg * 100 / (s32)maxHp;
        s32 score  = (outPct - inPct) - hazPct + (be->wins1v1 ? 45 : -25) + (be->fasterThanFoe ? 18 : -10);

        if (ab == ABILITY_INTIMIDATE && gSpeciesInfo[foeObs->species].baseAttack >= gSpeciesInfo[foeObs->species].baseSpAttack)
            score += 22;
        if (ab == ABILITY_SHADOW_TAG || ab == ABILITY_ARENA_TRAP || ab == ABILITY_MAGNET_PULL)
            score += 25;
        if (bestIn == 0) // Type/ability immunity to opponent's moves!
            score += 55;
        be->matchupScore = (s16)max(-200, min(200, score));
    }
}

static void NdRecomputeTeamCoverageSummary(void)
{
    u8 me = sSearch.battler;
    u8 foe = sSearch.primaryFoe;
    const struct AiDistillMonObs *myObs = &sSearch.obs.mons[me];
    const struct AiDistillMonObs *foeObs = &sSearch.obs.mons[foe];
    u32 i;
    u16 bestActiveOut = 0, bestActiveIn = 0, bestActiveMinOut = 0;
    u32 mySpd, foeSpd;
    bool32 activeFirst;
    s32 myAnswers = 0, theirThreat = 0;
    s32 sumBenchMatchup = 0, benchCount = 0;

    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        const struct AiDistillMoveObs *mv = &sSearch.obs.moves[i];
        u32 t;
        if (!mv->usable || mv->isStatus)
            continue;
        for (t = 0; t < mv->targetCount; t++)
        {
            if (mv->targets[t] != foe)
                continue;
            if (mv->dmgMedian[t] > bestActiveOut)
                bestActiveOut = mv->dmgMedian[t];
            if (mv->dmgMin[t] > bestActiveMinOut)
                bestActiveMinOut = mv->dmgMin[t];
        }
    }
    for (i = 0; i < ND_MAX_OPP_COLS; i++)
    {
        if (sSearch.oppColDmgToActive[0][i] > bestActiveIn)
            bestActiveIn = sSearch.oppColDmgToActive[0][i];
    }

    mySpd = NdEffectiveSpeed(&sSearch.obs, me, myObs->stats[2], myObs->ability, myObs->item);
    foeSpd = NdEffectiveSpeed(&sSearch.obs, foe, sSearch.particles[0].stats[2], sSearch.particles[0].ability, sSearch.particles[0].item);
    activeFirst = NdStrikesFirst(0, mySpd, 0, foeSpd);

    sSearch.activeHkoOut = (u8)NdHitsToKO(bestActiveOut, foeObs->hp);
    sSearch.activeMinHkoOut = (u8)NdHitsToKO(bestActiveMinOut, foeObs->hp);
    sSearch.activeHkoIn  = (u8)NdHitsToKO(bestActiveIn, myObs->hp);
    sSearch.activeWins1v1 = (sSearch.activeHkoIn > sSearch.activeHkoOut
                          || (sSearch.activeHkoIn == sSearch.activeHkoOut && activeFirst)) ? 1 : 0;

    {
        s32 outPct = foeObs->hp > 0 ? min(130, (s32)bestActiveOut * 100 / (s32)foeObs->hp) : 0;
        s32 inPct  = myObs->hp > 0 ? min(150, (s32)bestActiveIn * 100 / (s32)myObs->hp) : 150;
        sSearch.activeMatchupScore = (s16)max(-200, min(200, (outPct - inPct) + (sSearch.activeWins1v1 ? 40 : -25) + (activeFirst ? 15 : -10)));
    }

    if (sSearch.activeWins1v1)
        myAnswers++;
    else
        theirThreat++;

    for (i = 0; i < AI_DISTILL_PARTY_SIZE; i++)
    {
        if (i == myObs->partyIndex || !sSearch.bench[i].valid)
            continue;
        benchCount++;
        sumBenchMatchup += sSearch.bench[i].matchupScore;
        if (sSearch.bench[i].wins1v1 || sSearch.bench[i].hkoOut <= 2)
            myAnswers++;
        if (sSearch.bench[i].hkoIn <= 1 || (!sSearch.bench[i].fasterThanFoe && sSearch.bench[i].hkoIn <= 2))
            theirThreat++;
    }

    sSearch.myAnswersToActive = (s8)myAnswers;
    sSearch.theirAnswersToActive = (s8)max(1, (s32)foeObs->partyAlive - (sSearch.activeHkoOut <= 1 ? 1 : 0));
    sSearch.activeIsSoleAnswer = (sSearch.activeWins1v1 && myAnswers == 1 && myObs->partyAlive > 1) ? 1 : 0;

    // Coverage score (0..100): combines 1v1 win-path coverage over remaining teams + active & bench health
    {
        s32 myHpPct = (s32)myObs->hp * 100 / max(1, (s32)myObs->maxHp);
        s32 foeHpPct = (s32)foeObs->hp * 100 / max(1, (s32)foeObs->maxHp);
        s32 benchAvg = benchCount > 0 ? (sumBenchMatchup / benchCount) : 0;
        s32 myCov = 35 + myAnswers * 22 + (sSearch.activeWins1v1 ? 18 : -10) + (myHpPct / 4) + (benchAvg / 5);
        s32 theirCov = 35 + theirThreat * 22 + (!sSearch.activeWins1v1 ? 18 : -10) + (foeHpPct / 4);
        sSearch.myTeamCoverage = (s16)max(0, min(100, myCov));
        sSearch.theirTeamCoverage = (s16)max(0, min(100, theirCov));
    }
}

// ---------------------------------------------------------------------------
// Feature Computation & Simultaneous-Move Cell Evaluation
// ---------------------------------------------------------------------------

// Evaluates move effect utility in the current board context (returns 0 or negative
// when the effect is redundant, blocked, or fails on the current board).
// True for the moves whose value is realised by aiming them at our own ally.
// These are the only candidates that get a second row aimed at the partner.
static bool32 NdAllyTargetMove(u16 move)
{
    switch (GetMoveEffect(move))
    {
    case EFFECT_PURIFY:
    case EFFECT_POWER_SPLIT:
    case EFFECT_GUARD_SPLIT:
    case EFFECT_SPEED_SWAP:
    case EFFECT_SKILL_SWAP:
    case EFFECT_AFTER_YOU:
    case EFFECT_BEAT_UP:
    case EFFECT_STAT_CHANGE_MAGNETIC:
    case EFFECT_FLOWER_SHIELD:
    case EFFECT_DRAGON_CHEER:
    case EFFECT_ENTRAINMENT:
    case EFFECT_HEAL_PULSE:
        return TRUE;
    case EFFECT_STAT_CHANGE:
        // Coaching and Spicy Extract are ally-aimed by design.
        return GetMoveTarget(move) == TARGET_ALLY || move == MOVE_SPICY_EXTRACT;
    default:
        return FALSE;
    }
}

// How much aiming `move` at our partner helps us. Only effects that actually
// benefit the ally score positive; anything else returns a negative so the
// enemy-aimed row wins instead of the AI wasting a turn buffing the wrong side.
static s32 NdAllySupportValue(u16 move, u8 ally)
{
    const struct AiDistillMonObs *allyMon = &sSearch.obs.mons[ally];
    const struct AiDistillMonObs *myMon = &sSearch.obs.mons[sSearch.battler];
    enum BattleMoveEffects ef = GetMoveEffect(move);
    enum Ability allyAb = allyMon->ability;

    if (allyMon->hp == 0)
        return -200;

    switch (ef)
    {
    case EFFECT_PURIFY:
        return (allyMon->status1 != 0 && allyAb != ABILITY_GUTS && allyAb != ABILITY_POISON_HEAL
             && allyAb != ABILITY_MARVEL_SCALE && allyAb != ABILITY_QUICK_FEET
             && allyAb != ABILITY_TOXIC_BOOST && allyAb != ABILITY_FLARE_BOOST) ? 70 : -120;
    case EFFECT_POWER_SPLIT:
        // Give the partner our Attack when ours is higher.
        return (myMon->stats[0] > allyMon->stats[0] + 20) ? 55 : -40;
    case EFFECT_GUARD_SPLIT:
        return (myMon->stats[1] + myMon->stats[4] > allyMon->stats[1] + allyMon->stats[4] + 20) ? 40 : -30;
    case EFFECT_SPEED_SWAP:
        return (myMon->stats[2] > allyMon->stats[2] + 20) ? 35 : -30;
    case EFFECT_SKILL_SWAP:
        // Handing Contrary / a strong ability to an ally that wants it.
        return (myMon->ability == ABILITY_CONTRARY || myMon->ability == ABILITY_INTIMIDATE
             || myMon->ability == ABILITY_DRIZZLE || myMon->ability == ABILITY_DROUGHT) ? 55 : -45;
    case EFFECT_AFTER_YOU:
        return 45; // Lets the slower partner move first (Trick Room setup, strong hit)
    case EFFECT_BEAT_UP:
        return (allyAb == ABILITY_JUSTIFIED) ? 55 : -60;
    case EFFECT_STAT_CHANGE_MAGNETIC:
        // Gear Up / Magnetic Flux only help a Plus / Minus partner.
        return (allyAb == ABILITY_PLUS || allyAb == ABILITY_MINUS) ? 70 : -70;
    case EFFECT_FLOWER_SHIELD:
        return (allyMon->types[0] == TYPE_GRASS || allyMon->types[1] == TYPE_GRASS) ? 35 : -50;
    case EFFECT_DRAGON_CHEER:
        return (allyMon->types[0] == TYPE_DRAGON || allyMon->types[1] == TYPE_DRAGON) ? 45 : -50;
    case EFFECT_ENTRAINMENT:
        return (myMon->ability == ABILITY_TECHNICIAN || myMon->ability == ABILITY_INTIMIDATE
             || myMon->ability == ABILITY_REGENERATOR) ? 45 : -40;
    case EFFECT_HEAL_PULSE:
        return (allyMon->hp * 2 < allyMon->maxHp) ? 45 : -40;
    case EFFECT_STAT_CHANGE:
        // Spicy Extract raises the ally's Attack and Sp. Atk sharply; worthless
        // on a special-only partner without a Clear Amulet to eat the Defense drop.
        if (move == MOVE_SPICY_EXTRACT)
            return (allyMon->item != ITEM_NONE && GetItemHoldEffect(allyMon->item) == HOLD_EFFECT_CLEAR_AMULET) ? 50 : -50;
        return 30; // Coaching: +Atk/+Def on the partner
    default:
        return -60;
    }
}

// Per-decision memo for the two pieces of tactical state that are expensive to
// recompute for every cell: whether the party has a curable status at all, and
// the marginal damage each of our move slots gains from a self stat boost.
// Both are properties of the board, not of the cell, so they are computed once
// in AiDistill_SearchBegin instead of ~240 times per decision.
struct NdAuxCache
{
    u8 valid;
    u8 partyStatused;
    s32 boostGainAtk[MAX_MON_MOVES]; // gain from +1 Atk/+1 SpA on this slot, % of foe HP
    s32 boostGainDef[MAX_MON_MOVES]; // gain from +1 Def (Body Press), % of foe HP
};
static EWRAM_DATA struct NdAuxCache sNdAux;

static void NdBuildAuxCache(void)
{
    const struct AiDistillMonObs *myMon = &sSearch.obs.mons[sSearch.battler];
    const struct AiDistillMonObs *foeMon = &sSearch.obs.mons[sSearch.primaryFoe];
    struct Pokemon *cureParty = GetBattlerParty(sSearch.battler);
    u32 i, t;
    u16 foeHp = max(1, (u16)foeMon->hp);

    memset(&sNdAux, 0, sizeof(sNdAux));
    sNdAux.valid = 1;

    for (i = 0; i < AI_DISTILL_PARTY_SIZE; i++)
    {
        if (GetMonData(&cureParty[i], MON_DATA_SPECIES) == SPECIES_NONE)
            continue;
        if (GetMonData(&cureParty[i], MON_DATA_HP) == 0)
            continue;
        if (GetMonData(&cureParty[i], MON_DATA_STATUS) != 0)
            sNdAux.partyStatused = 1;
    }

    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        const struct AiDistillMoveObs *mv = &sSearch.obs.moves[i];
        s32 statAtk, statDef, beforeA, afterA, beforeD, afterD, dmg;
        if (!mv->usable || mv->isStatus || mv->targetCount == 0)
            continue;
        statAtk = (mv->category == DAMAGE_CATEGORY_SPECIAL) ? 3 : 0;
        statDef = 1;
        beforeA = (s32)NdApplyStatStage((u16)myMon->stats[statAtk], (u8)myMon->boosts[statAtk]);
        afterA = (s32)NdApplyStatStage((u16)myMon->stats[statAtk], (u8)min(MAX_STAT_STAGE, myMon->boosts[statAtk] + 1));
        beforeD = (s32)NdApplyStatStage((u16)myMon->stats[statDef], (u8)myMon->boosts[statDef]);
        afterD = (s32)NdApplyStatStage((u16)myMon->stats[statDef], (u8)min(MAX_STAT_STAGE, myMon->boosts[statDef] + 1));
        for (t = 0; t < mv->targetCount; t++)
        {
            if (mv->targets[t] != sSearch.primaryFoe)
                continue;
            dmg = mv->dmgMedian[t];
            if (mv->effect == EFFECT_BODY_PRESS)
            {
                if (beforeD > 0 && afterD > beforeD)
                    sNdAux.boostGainDef[i] = ((dmg * afterD) / beforeD - dmg) * 100 / foeHp;
            }
            else if (beforeA > 0 && afterA > beforeA)
                sNdAux.boostGainAtk[i] = ((dmg * afterA) / beforeA - dmg) * 100 / foeHp;
            break;
        }
    }
}

// Marginal damage our damaging moves gain from a self stat boost, as a
// percentage of the defender's HP, read from the per-decision cache.
static s32 NdSelfBoostDamageGain(const struct AdditionalEffect *add)
{
    s32 gain = 0;
    u32 i;
    if (add == NULL)
        return 0;
    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        if (add->defense > 0)
            gain += sNdAux.boostGainDef[i];
        if (add->attack > 0 || add->spAtk > 0)
            gain += sNdAux.boostGainAtk[i];
    }
    return min(60, gain);
}

static s32 NdContextualMoveEffectAndTactics(const struct NdAction *act, u8 pIdx, u8 oppCol,
                                            bool32 meFirst, s32 dmgDealt, s32 dmgTaken,
                                            s32 *outSetup, s32 *outStatusDisrupt,
                                            s32 *outHeal, s32 *outFieldAsset)
{
    const struct AiDistillObs *obs = &sSearch.obs;
    u8 me = obs->battler;
    u8 target = act->target;
    const struct AiDistillMonObs *myMon = &obs->mons[me];
    const struct AiDistillMonObs *foeMon = &obs->mons[target];
    const struct NdBeliefMon *foeBel = &sSearch.particles[pIdx];
    const struct AiDistillMoveObs *mv = &obs->moves[act->slot];
    enum BattleMoveEffects ef = mv->effect;
    u8 mySide = GetBattlerSide(me) == B_SIDE_PLAYER ? 0 : 1;
    u8 foeSide = mySide ^ 1;
    s32 hpMe = myMon->hp;
    s32 maxHpMe = max(1, (s32)myMon->maxHp);
    s32 hpPctMe = (hpMe * 100) / maxHpMe;
    s32 baseEff = NdEffectValue(ef);
    bool32 oppSwitches = (oppCol >= foeBel->moveCount);
    bool32 weSurviveTurn = (dmgTaken < hpMe);

    *outSetup = 0;
    *outStatusDisrupt = 0;
    *outHeal = 0;
    *outFieldAsset = 0;

    // Useless / do-nothing / doubles-only moves in singles
    if (ef == EFFECT_DO_NOTHING || ef == EFFECT_CELEBRATE || ef == EFFECT_HOLD_HANDS || ef == EFFECT_HAPPY_HOUR)
        return -120;
    if (!obs->doubles && (ef == EFFECT_HELPING_HAND || ef == EFFECT_FOLLOW_ME || ef == EFFECT_ALLY_SWITCH
                       || ef == EFFECT_INSTRUCT || ef == EFFECT_AFTER_YOU || ef == EFFECT_QUASH
                       || ef == EFFECT_DRAGON_CHEER || ef == EFFECT_HEAL_PULSE))
        return -120;

    // First-turn-only moves (Fake Out, First Impression, Mat Block) fail after first turn on field
    if ((ef == EFFECT_FIRST_TURN_ONLY || ef == EFFECT_MAT_BLOCK) && !IsBattlersFirstTurn(me))
        return -120;

    // Sleep Talk / Snore fail when not asleep
    if ((ef == EFFECT_SLEEP_TALK || ef == EFFECT_SNORE) && !(myMon->status1 & STATUS1_SLEEP))
        return -110;

    // Dream Eater fails unless target is asleep
    if (ef == EFFECT_DREAM_EATER && !(foeMon->status1 & STATUS1_SLEEP) && foeBel->ability != ABILITY_COMATOSE)
        return -110;

    // Disable fails if target has no last used move or is already disabled
    if (ef == EFFECT_DISABLE && (gLastMoves[target] == MOVE_NONE || gLastMoves[target] == MOVE_UNAVAILABLE || foeMon->volDisableTimer != 0))
        return -110;

    // Recycle fails if battler holds an item or hasn't consumed one
    if (ef == EFFECT_RECYCLE && (myMon->item != ITEM_NONE || GetBattlerPartyState(me)->usedHeldItem == ITEM_NONE))
        return -110;

    // Belch / Stuff Cheeks / Last Resort / Steel Roller / Spit Up checks
    if (ef == EFFECT_BELCH && !GetBattlerPartyState(me)->ateBerry)
        return -110;
    if (ef == EFFECT_STEEL_ROLLER && obs->terrain == B_TERRAIN_NONE)
        return -110;
    if (ef == EFFECT_LAST_RESORT && !CanUseLastResort(me))
        return -110;
    if (ef == EFFECT_SPIT_UP && gBattleMons[me].volatiles.stockpileCounter == 0)
        return -110;
    if (ef == EFFECT_SWALLOW && (gBattleMons[me].volatiles.stockpileCounter == 0 || hpPctMe >= 95))
        return -110;

    // Low-value / speculative status gimmicks (Snatch, Magic Coat, Mud/Water Sport, Mimic, Metronome, etc.)
    if (ef == EFFECT_SNATCH || ef == EFFECT_MAGIC_COAT || ef == EFFECT_MUD_SPORT || ef == EFFECT_WATER_SPORT
     || ef == EFFECT_TELEKINESIS || ef == EFFECT_EMBARGO || ef == EFFECT_POWDER || ef == EFFECT_ION_DELUGE
     || ef == EFFECT_ELECTRIFY || ef == EFFECT_FAIRY_LOCK || ef == EFFECT_TEATIME || ef == EFFECT_BESTOW
     || ef == EFFECT_CONVERSION || ef == EFFECT_CONVERSION_2 || ef == EFFECT_CAMOUFLAGE || ef == EFFECT_REFLECT_TYPE
     || ef == EFFECT_ROLE_PLAY || ef == EFFECT_SKILL_SWAP || ef == EFFECT_ENTRAINMENT || ef == EFFECT_DOODLE
     || ef == EFFECT_POWER_SWAP || ef == EFFECT_GUARD_SWAP || ef == EFFECT_HEART_SWAP || ef == EFFECT_SPEED_SWAP
     || ef == EFFECT_POWER_TRICK || ef == EFFECT_POWER_SPLIT || ef == EFFECT_GUARD_SPLIT || ef == EFFECT_PSYCH_UP
     || ef == EFFECT_MIMIC || ef == EFFECT_SKETCH || ef == EFFECT_METRONOME || ef == EFFECT_COPYCAT
     || ef == EFFECT_MIRROR_MOVE || ef == EFFECT_ME_FIRST || ef == EFFECT_ASSIST || ef == EFFECT_IMPRISON
     || ef == EFFECT_GRUDGE || ef == EFFECT_SPITE || ef == EFFECT_MIRACLE_EYE || ef == EFFECT_FORESIGHT
     || ef == EFFECT_LOCK_ON || ef == EFFECT_LASER_FOCUS || ef == EFFECT_GRAVITY || ef == EFFECT_WONDER_ROOM
     || ef == EFFECT_MAGIC_ROOM || ef == EFFECT_ROTOTILLER || ef == EFFECT_FLOWER_SHIELD
     || ef == EFFECT_STAT_CHANGE_MAGNETIC || ef == EFFECT_STOCKPILE || ef == EFFECT_CHARGE)
        return -55;
    // Self-sacrifice moves (Explosion, Self-Destruct, Misty Explosion, Memento, Final Gambit, Healing Wish, Lunar Dance)
    if (IsExplosionMove(act->move) || ef == EFFECT_MEMENTO || ef == EFFECT_FINAL_GAMBIT
     || ef == EFFECT_HEALING_WISH || ef == EFFECT_LUNAR_DANCE)
    {
        if (myMon->partyAlive <= 1)
            return -140; // Never suicide with our last remaining Pokemon!
        if (hpPctMe > 45)
            return -75;  // Don't throw away a healthy Pokemon
        if (hpPctMe <= 30 && meFirst)
            return 25;   // Good value as a low-HP outgoing sacrifice
        return -45;
    }

    // ---- Flag-driven status preference (AI_FLAG_POWERFUL_STATUS) -------------
    // The flag exists to make the AI value a turn of field/status setup over
    // immediate chip damage; honour it for field setters and self boosts.
    if ((sSearch.flags & AI_FLAG_POWERFUL_STATUS) != 0
     && (ef == EFFECT_WEATHER || ef == EFFECT_TRICK_ROOM || ef == EFFECT_TAILWIND
      || ef == EFFECT_REFLECT || ef == EFFECT_LIGHT_SCREEN || ef == EFFECT_AURORA_VEIL
      || ef == EFFECT_STEALTH_ROCK || ef == EFFECT_SPIKES || ef == EFFECT_TOXIC_SPIKES
      || ef == EFFECT_STICKY_WEB || ef == EFFECT_STAT_CHANGE || ef == EFFECT_GRAVITY
      || ef == EFFECT_TERRAIN))
    {
        // An already-correct field state is still a wasted turn.
        if (!(ef == EFFECT_WEATHER && (obs->weather & (1u << GetMoveWeatherType(act->move))))
         && !(ef == EFFECT_TRICK_ROOM && sSearch.rules.trickRoomActive))
        {
            *outFieldAsset += 40;
            *outSetup += (ef == EFFECT_STAT_CHANGE) ? 30 : 20;
            return baseEff + 45;
        }
    }

    // ---- Focus Energy / Laser Focus -----------------------------------------
    // Worth a turn when we actually carry a high crit-stage move and the boost
    // is not already up; pointless otherwise.
    if (ef == EFFECT_FOCUS_ENERGY || ef == EFFECT_LASER_FOCUS)
    {
        bool32 critMove = FALSE;
        u32 s;
        if (ef == EFFECT_FOCUS_ENERGY && myMon->volFocusEnergy)
            return -95; // Already active
        for (s = 0; s < MAX_MON_MOVES; s++)
        {
            const struct AiDistillMoveObs *m2 = &obs->moves[s];
            if (m2->move != MOVE_NONE && m2->usable && !m2->isStatus
             && (GetMoveCriticalHitStage(m2->move) > 0 || gMovesInfo[m2->move].alwaysCriticalHit))
                critMove = TRUE;
        }
        if (!critMove)
            return -60;
        *outSetup = 55;
        return baseEff + 25;
    }

    // ---- Ability overwrite / swap (Simple Beam, Worry Seed, Skill Swap) -----
    // Only worth a turn when the exchange is strictly in our favour: the foe
    // loses an ability that helps it (Contrary, Poison Heal, Guts) or gains a
    // useless one (Simple onto a Contrary user, Insomnia onto a Rest user).
    if (ef == EFFECT_OVERWRITE_ABILITY || ef == EFFECT_SKILL_SWAP)
    {
        bool32 foeRest = FALSE;
        bool32 foeContrary = (foeBel->ability == ABILITY_CONTRARY);
        u32 s;
        for (s = 0; s < MAX_MON_MOVES; s++)
            if (foeBel->moves[s] == MOVE_REST)
                foeRest = TRUE;
        if (gLastMoves[target] != MOVE_NONE && gLastMoves[target] != MOVE_UNAVAILABLE
         && GetMoveEffect(gLastMoves[target]) == EFFECT_REST)
            foeRest = TRUE;
        if (foeContrary)
        {
            *outStatusDisrupt = 55;
            return baseEff + 30;
        }
        if (foeRest)
        {
            *outStatusDisrupt = 55;
            return baseEff + 30;
        }
        if (foeBel->ability == ABILITY_POISON_HEAL || foeBel->ability == ABILITY_GUTS
         || foeBel->ability == ABILITY_MAGIC_BOUNCE || foeBel->ability == ABILITY_LEVITATE
         || foeBel->ability == ABILITY_WONDER_GUARD)
        {
            *outStatusDisrupt = 45;
            return baseEff + 22;
        }
        return -55;
    }

    // ---- Team status cure (Heal Bell, Aromatherapy, Refresh, Purify) --------
    // The engine already owns both rules this depends on: `AnyPartyMemberStatused`
    // encodes the Heal Bell vs Soundproof interaction per B_HEAL_BELL_SOUNDPROOF,
    // and `ShouldCureStatus` encodes when curing is worthwhile at all (it returns
    // false for a holder whose ability turns the status into an advantage, e.g.
    // Guts, Poison Heal, Marvel Scale).
    if (ef == EFFECT_HEAL_BELL || ef == EFFECT_REFRESH || ef == EFFECT_PURIFY)
    {
        bool32 soundproofMatters = IsSoundMove(act->move);
        if (ef == EFFECT_PURIFY)
        {
            // Doubles: cure the partner. Singles: cure the foe only when their
            // ability makes the status an advantage for them (Guts).
            enum BattlerId cureTarget = obs->doubles ? GetPartnerBattler(me) : target;
            if (obs->doubles)
            {
                if (!IsBattlerAlive(cureTarget) || obs->mons[cureTarget].status1 == 0
                 || !ShouldCureStatus(me, cureTarget, gAiLogicData))
                    return -85;
                *outHeal = 55;
                *outStatusDisrupt = 35;
                return baseEff + 30;
            }
            if (foeMon->status1 == 0
             || (foeBel->ability != ABILITY_GUTS && foeBel->ability != ABILITY_QUICK_FEET
              && foeBel->ability != ABILITY_MARVEL_SCALE && foeBel->ability != ABILITY_TOXIC_BOOST
              && foeBel->ability != ABILITY_FLARE_BOOST && foeBel->ability != ABILITY_POISON_HEAL))
                return -85;
            *outStatusDisrupt = 50;
            return baseEff + 28;
        }
        // Cheap pre-check from the per-decision cache; the engine helper is only
        // consulted when there is something to cure and Soundproof could matter.
        if (!sNdAux.partyStatused)
            return -80; // Nothing to cure anywhere on the team
        if (!AnyPartyMemberStatused(me, soundproofMatters))
            return -80;
        *outHeal = 45;
        return baseEff + 20;
    }

    // ---- Sleep-only moves (Sleep Talk, Snore) ------------------------------
    // Already rejected when awake above; when asleep they are the only action.
    if ((ef == EFFECT_SLEEP_TALK || ef == EFFECT_SNORE) && (myMon->status1 & STATUS1_SLEEP))
    {
        *outSetup = 40;
        return baseEff + 35;
    }

    // ---- Stockpile / Spit Up chain -----------------------------------------
    if (ef == EFFECT_STOCKPILE)
    {
        u32 haveSpit = 0, haveSwallow = 0, s;
        for (s = 0; s < MAX_MON_MOVES; s++)
        {
            if (!obs->moves[s].usable)
                continue;
            if (obs->moves[s].move == MOVE_SPIT_UP)
                haveSpit = 1;
            if (gMovesInfo[obs->moves[s].move].effect == EFFECT_SWALLOW)
                haveSwallow = 1;
        }
        if (!haveSpit && !haveSwallow)
            return -50;
        if (gBattleMons[me].volatiles.stockpileCounter >= 3)
            return -40;
        *outSetup = 55;
        return baseEff + 22;
    }

    // ---- Field-wide tempo / accuracy effects -------------------------------
    if (ef == EFFECT_GRAVITY)
    {
        bool32 benefits = FALSE;
        u32 s;
        if (gFieldStatuses & STATUS_FIELD_GRAVITY)
            return -85;
        for (s = 0; s < MAX_MON_MOVES; s++)
        {
            const struct AiDistillMoveObs *m2 = &obs->moves[s];
            if (m2->move == MOVE_NONE || !m2->usable || m2->isStatus)
                continue;
            // Grounded-only or accuracy-poor moves gain from Gravity.
            if (gMovesInfo[m2->move].accuracy != 0 && gMovesInfo[m2->move].accuracy < 100)
                benefits = TRUE;
        }
        if (!benefits)
            return -45;
        *outFieldAsset = 45;
        return baseEff + 20;
    }
    if (ef == EFFECT_ROTOTILLER)
    {
        // Only useful with an ungrounded Grass-type ally and no terrain running.
        if (!obs->doubles || obs->terrain != B_TERRAIN_NONE)
            return -55;
        *outFieldAsset = 40;
        return baseEff + 15;
    }
    if (ef == EFFECT_FLOWER_SHIELD)
    {
        if (!obs->doubles)
            return -55;
        *outFieldAsset = 40;
        return baseEff + 15;
    }
    if (ef == EFFECT_STUFF_CHEEKS)
    {
        if (myMon->item == ITEM_NONE || hpPctMe >= 90)
            return -60; // Needs a berry to eat and HP to spend
        *outSetup = 45;
        *outHeal = 30;
        return baseEff + 18;
    }
    if (ef == EFFECT_COURT_CHANGE)
    {
        bool32 myHaz = IsHazardOnSide(mySide, HAZARDS_SPIKES) || IsHazardOnSide(mySide, HAZARDS_STEALTH_ROCK)
                    || IsHazardOnSide(mySide, HAZARDS_TOXIC_SPIKES) || IsHazardOnSide(mySide, HAZARDS_STICKY_WEB);
        bool32 foeHaz = IsHazardOnSide(foeSide, HAZARDS_SPIKES) || IsHazardOnSide(foeSide, HAZARDS_STEALTH_ROCK)
                     || IsHazardOnSide(foeSide, HAZARDS_TOXIC_SPIKES) || IsHazardOnSide(foeSide, HAZARDS_STICKY_WEB);
        // Court Change swaps the two sides: worth it to shed our hazards, and
        // also to dump the foe's own hazards back onto them.
        if (!myHaz && !foeHaz)
            return -55;
        *outFieldAsset = 45;
        return baseEff + 22;
    }
    if (ef == EFFECT_DRAGON_CHEER)
    {
        u32 s;
        bool32 dragon = FALSE;
        if (!obs->doubles)
            return -55;
        for (s = 0; s < MAX_MON_MOVES; s++)
            if (obs->moves[s].move != MOVE_NONE && obs->moves[s].usable && !obs->moves[s].isStatus
             && GetMoveType(obs->moves[s].move) == TYPE_DRAGON)
                dragon = TRUE;
        if (!dragon)
            return -55;
        *outSetup = 45;
        return baseEff + 20;
    }
    if (ef == EFFECT_STAT_CHANGE_MAGNETIC || ef == EFFECT_ENTRAINMENT)
    {
        // Gear Up / Magnetic Flux need a Plus/Minus/Min us partner; Entrainment
        // only pays when our ability beats the partner's.
        if (!obs->doubles)
            return -50;
        *outFieldAsset = 40;
        return baseEff + 18;
    }

    // ---- Counter / Mirror Coat under risk ------------------------------------
    if (ef == EFFECT_REFLECT_DAMAGE)
    {
        bool32 risky = (sSearch.flags & (AI_FLAG_RISKY | AI_FLAG_PREFER_HIGHEST_DAMAGE_MOVE)) != 0;
        if (dmgTaken == 0)
            return -60; // Nothing to reflect this turn
        if (risky || dmgTaken < hpMe)
        {
            // A reflected hit that KOs the attacker is worth the gamble.
            if (dmgTaken * 2 >= foeMon->hp)
                return baseEff + 40;
            if (risky)
                return baseEff + 20;
            return -25;
        }
        return -60;
    }

    if (ef == EFFECT_ENDURE)
    {
        enum HoldEffect he = (myMon->item != ITEM_NONE) ? GetItemHoldEffect(myMon->item) : HOLD_EFFECT_NONE;
        bool32 endureUseful = (myMon->volProtectUses == 0)
            && !meFirst && dmgTaken >= hpMe && hpMe > 1
            && (he == HOLD_EFFECT_CUSTAP_BERRY || he == HOLD_EFFECT_WEAKNESS_POLICY);
        return endureUseful ? 35 : -110;
    }
    if (ef == EFFECT_STAT_CHANGE_ON_STATUS)
    {
        if (!(foeMon->status1 & STATUS1_PSN_ANY) || foeMon->volSubstitute)
            return -110;
        *outStatusDisrupt = 48;
        return 25;
    }
    if (ef == EFFECT_TOXIC_THREAD)
    {
        if (foeMon->volSubstitute)
            return -95;
        *outStatusDisrupt = 45;
        return 25;
    }
    // Protect / Detect / King's Shield / Spiky Shield / Baneful Bunker
    if (ef == EFFECT_PROTECT)
    {
        if (myMon->volProtectUses > 0)
            return -95; // Consecutive Protect very likely to fail
        if (oppSwitches)
            return -35;
        // Useful when we have Leftovers/Wish/Leech Seed/Toxic ticking or in doubles when partner attacks
        if ((foeMon->status1 & (STATUS1_PSN_ANY | STATUS1_BURN)) || foeMon->volLeechSeed || myMon->volAquaRing
         || (myMon->item != ITEM_NONE && GetItemHoldEffect(myMon->item) == HOLD_EFFECT_LEFTOVERS)
         || obs->doubles)
        {
            *outHeal += 25;
            return 28;
        }
        return -18;
    }

    // Powder / Spore move immunity check (Grass-type in Gen 6+, Overcoat, Safety Goggles)
    if (gMovesInfo[act->move].powderMove)
    {
        bool32 moldBrk = (myMon->ability == ABILITY_MOLD_BREAKER || myMon->ability == ABILITY_TERAVOLT || myMon->ability == ABILITY_TURBOBLAZE || gMovesInfo[act->move].ignoresTargetAbility);
        if ((sSearch.rules.powderGrassGen >= GEN_6 && (foeMon->types[0] == TYPE_GRASS || foeMon->types[1] == TYPE_GRASS))
         || (!moldBrk && foeBel->ability == ABILITY_OVERCOAT)
         || (foeBel->item != ITEM_NONE && GetItemHoldEffect(foeBel->item) == HOLD_EFFECT_SAFETY_GOGGLES))
            return -100;
    }

    // Recovery moves
    if (ef == EFFECT_RESTORE_HP || ef == EFFECT_SOFTBOILED || ef == EFFECT_ROOST
     || ef == EFFECT_MORNING_SUN || ef == EFFECT_SYNTHESIS || ef == EFFECT_MOONLIGHT
     || ef == EFFECT_SHORE_UP || ef == EFFECT_STRENGTH_SAP || ef == EFFECT_REST
     || ef == EFFECT_WISH || ef == EFFECT_LIFE_DEW || ef == EFFECT_JUNGLE_HEALING)
    {
        s32 healAmt = (ef == EFFECT_REST) ? (maxHpMe - hpMe) : (maxHpMe / 2);
        s32 hpBeforeHit = meFirst ? min(maxHpMe, hpMe + healAmt) : hpMe;
        s32 hpEnd;
        if (hpPctMe >= 85)
        {
            *outHeal = -40;
            return -55; // Do not waste turn healing at full HP
        }
        if (dmgTaken >= hpBeforeHit)
            return -70; // We die even with the heal
        hpEnd = min(maxHpMe, (meFirst ? hpBeforeHit - dmgTaken : hpMe - dmgTaken + healAmt));
        if (hpEnd <= hpMe + maxHpMe / 20)
            return -35; // Incoming attack deals as much or more than we heal
        *outHeal = min(90, ((hpEnd - hpMe) * 100) / maxHpMe + (100 - hpPctMe) / 2);
        return baseEff > 38 ? baseEff : 38;
    }

    // Weather setup moves (Rain Dance, Sunny Day, Sandstorm, Hail / Snowscape,
    // Chilly Reception). GetMoveWeatherType returns a BATTLE_WEATHER_* index;
    // obs->weather is the B_WEATHER_* bitmask, so convert once.
    if (ef == EFFECT_WEATHER)
    {
        u32 mwIdx = GetMoveWeatherType(act->move);
        u32 mwBit = 1u << mwIdx;
        if (mwIdx == BATTLE_WEATHER_RAIN)
            mwBit = B_WEATHER_RAIN;
        else if (mwIdx == BATTLE_WEATHER_SUN)
            mwBit = B_WEATHER_SUN;
        if (foeBel->ability == ABILITY_CLOUD_NINE || foeBel->ability == ABILITY_AIR_LOCK
         || myMon->ability == ABILITY_CLOUD_NINE || myMon->ability == ABILITY_AIR_LOCK
         || (obs->weather & (B_WEATHER_PRIMAL_ANY)))
            return -95; // Weather cannot take effect at all
        if (obs->weather & mwBit)
            return -95; // Already the current weather
        if ((mwIdx == BATTLE_WEATHER_RAIN && (myMon->ability == ABILITY_SWIFT_SWIM || myMon->ability == ABILITY_RAIN_DISH || myMon->ability == ABILITY_DRY_SKIN || myMon->ability == ABILITY_HYDRATION))
         || (mwIdx == BATTLE_WEATHER_SUN && (myMon->ability == ABILITY_CHLOROPHYLL || myMon->ability == ABILITY_SOLAR_POWER || myMon->ability == ABILITY_FLOWER_GIFT || myMon->ability == ABILITY_HARVEST || myMon->ability == ABILITY_PROTOSYNTHESIS))
         || (mwIdx == BATTLE_WEATHER_SANDSTORM && (myMon->ability == ABILITY_SAND_RUSH || myMon->ability == ABILITY_SAND_FORCE || myMon->ability == ABILITY_SAND_VEIL))
         || ((mwIdx == BATTLE_WEATHER_HAIL || mwIdx == BATTLE_WEATHER_SNOW) && (myMon->ability == ABILITY_SLUSH_RUSH || myMon->ability == ABILITY_ICE_BODY || myMon->ability == ABILITY_SNOW_CLOAK || myMon->ability == ABILITY_ICE_FACE))
         || (obs->doubles && IsBattlerAlive(GetPartnerBattler(me)) && obs->mons[GetPartnerBattler(me)].ability == myMon->ability))
        {
            *outFieldAsset = 65;
            *outSetup = 45;
            return 45;
        }
        return -25; // No ability of ours benefits: a wasted turn in singles
    }

    // Entry Hazards (Stealth Rock, Spikes, Toxic Spikes, Sticky Web)
    if (ef == EFFECT_STEALTH_ROCK || ef == EFFECT_SPIKES || ef == EFFECT_TOXIC_SPIKES || ef == EFFECT_STICKY_WEB)
    {
        s32 benchFoes = (s32)foeMon->partyAlive - 1;
        if (benchFoes <= 0)
            return -80; // Useless when opponent has no bench mons left!
        if (foeBel->ability == ABILITY_MAGIC_BOUNCE)
            return -100;
        if (ef == EFFECT_STEALTH_ROCK && IsHazardOnSide(foeSide, HAZARDS_STEALTH_ROCK))
            return -95;
        if (ef == EFFECT_STICKY_WEB && IsHazardOnSide(foeSide, HAZARDS_STICKY_WEB))
            return -95;
        if (ef == EFFECT_SPIKES && gSideTimers[foeSide].spikesAmount >= 3)
            return -95;
        if (ef == EFFECT_TOXIC_SPIKES && gSideTimers[foeSide].toxicSpikesAmount >= 2)
            return -95;
        if (!weSurviveTurn && !meFirst)
            return -60;
        *outFieldAsset = min(90, benchFoes * 28 + (oppSwitches ? 25 : 0));
        *outSetup = min(70, benchFoes * 22);
        return baseEff;
    }

    // Screens & Tailwind / Trick Room
    if (ef == EFFECT_REFLECT || ef == EFFECT_LIGHT_SCREEN || ef == EFFECT_AURORA_VEIL)
    {
        u32 mySt = obs->sideStatus[mySide];
        if (ef == EFFECT_REFLECT && (mySt & SIDE_STATUS_REFLECT))
            return -90;
        if (ef == EFFECT_LIGHT_SCREEN && (mySt & SIDE_STATUS_LIGHTSCREEN))
            return -90;
        if (ef == EFFECT_AURORA_VEIL && ((mySt & SIDE_STATUS_AURORA_VEIL) || !(obs->weather & (B_WEATHER_HAIL | B_WEATHER_SNOW))))
            return -95;
        *outFieldAsset = 48;
        return baseEff;
    }
    if (ef == EFFECT_TAILWIND)
    {
        if (obs->sideStatus[mySide] & SIDE_STATUS_TAILWIND)
            return -90;
        *outFieldAsset = 52;
        return baseEff;
    }
    if (ef == EFFECT_TRICK_ROOM)
    {
        if (sSearch.rules.trickRoomActive)
            return -60;
        if (myMon->stats[2] < foeBel->stats[2])
        {
            *outFieldAsset = 55;
            return baseEff;
        }
        return -45;
    }

    // Hazard clearing (Rapid Spin, Defog, Tidy Up, Court Change)
    if (ef == EFFECT_RAPID_SPIN || ef == EFFECT_DEFOG || ef == EFFECT_TIDY_UP || ef == EFFECT_COURT_CHANGE)
    {
        bool32 myHaz = IsHazardOnSide(mySide, HAZARDS_SPIKES) || IsHazardOnSide(mySide, HAZARDS_STEALTH_ROCK)
                    || IsHazardOnSide(mySide, HAZARDS_TOXIC_SPIKES) || IsHazardOnSide(mySide, HAZARDS_STICKY_WEB);
        if (myHaz && myMon->partyAlive > 1)
            *outFieldAsset += 50;
        else if (ef == EFFECT_DEFOG && !(obs->sideStatus[foeSide] & (SIDE_STATUS_REFLECT | SIDE_STATUS_LIGHTSCREEN | SIDE_STATUS_AURORA_VEIL)))
            return -55;
    }
    // Non-volatile status (Sleep, Paralysis, Burn, Poison/Toxic) & Yawn / Leech Seed
    if (ef == EFFECT_NON_VOLATILE_STATUS || ef == EFFECT_YAWN || ef == EFFECT_DARK_VOID)
    {
        enum MoveEffect nv = GetMoveNonVolatileStatus(act->move);
        bool32 moldBrk = (myMon->ability == ABILITY_MOLD_BREAKER || myMon->ability == ABILITY_TERAVOLT || myMon->ability == ABILITY_TURBOBLAZE || gMovesInfo[act->move].ignoresTargetAbility);
        enum Ability fAb = moldBrk ? ABILITY_NONE : foeBel->ability;
        enum HoldEffect fHe = (foeBel->item != ITEM_NONE) ? GetItemHoldEffect(foeBel->item) : HOLD_EFFECT_NONE;

        if (foeMon->status1 != 0 || foeMon->volSubstitute || (obs->sideStatus[foeSide] & SIDE_STATUS_SAFEGUARD)
         || fAb == ABILITY_GOOD_AS_GOLD || fAb == ABILITY_MAGIC_BOUNCE
         || fAb == ABILITY_PURIFYING_SALT || fAb == ABILITY_COMATOSE
         || fAb == ABILITY_GUTS || fAb == ABILITY_MARVEL_SCALE || fAb == ABILITY_QUICK_FEET
         || fHe == HOLD_EFFECT_CURE_STATUS)
            return -95;
        if (ef == EFFECT_YAWN && foeMon->volYawn)
            return -95;
        if (nv == MOVE_EFFECT_BURN
         && (foeMon->types[0] == TYPE_FIRE || foeMon->types[1] == TYPE_FIRE
          || fAb == ABILITY_WATER_VEIL || fAb == ABILITY_WATER_BUBBLE || fAb == ABILITY_THERMAL_EXCHANGE
          || fAb == ABILITY_FLASH_FIRE || fAb == ABILITY_FLARE_BOOST || fHe == HOLD_EFFECT_CURE_BRN))
            return -95;
        if (nv == MOVE_EFFECT_PARALYSIS
         && ((GetConfig(B_PARALYZE_ELECTRIC) >= GEN_6 && (foeMon->types[0] == TYPE_ELECTRIC || foeMon->types[1] == TYPE_ELECTRIC))
          || (gMovesInfo[act->move].type == TYPE_ELECTRIC && (foeMon->types[0] == TYPE_GROUND || foeMon->types[1] == TYPE_GROUND || fAb == ABILITY_VOLT_ABSORB || fAb == ABILITY_LIGHTNING_ROD || fAb == ABILITY_MOTOR_DRIVE))
          || fAb == ABILITY_LIMBER || fHe == HOLD_EFFECT_CURE_PAR))
            return -95;
        if ((nv == MOVE_EFFECT_POISON || nv == MOVE_EFFECT_TOXIC)
         && ((myMon->ability != ABILITY_CORROSION && (foeMon->types[0] == TYPE_POISON || foeMon->types[1] == TYPE_POISON || foeMon->types[0] == TYPE_STEEL || foeMon->types[1] == TYPE_STEEL))
          || fAb == ABILITY_IMMUNITY || fAb == ABILITY_PASTEL_VEIL || fAb == ABILITY_POISON_HEAL || fAb == ABILITY_TOXIC_BOOST || fHe == HOLD_EFFECT_CURE_PSN))
            return -95;
        if ((nv == MOVE_EFFECT_SLEEP || ef == EFFECT_YAWN || ef == EFFECT_DARK_VOID)
         && (fAb == ABILITY_INSOMNIA || fAb == ABILITY_VITAL_SPIRIT || fAb == ABILITY_SWEET_VEIL
          || fHe == HOLD_EFFECT_CURE_SLP
          || (obs->terrain == B_TERRAIN_ELECTRIC && AI_IsBattlerGrounded(target))))
            return -95;
        if (obs->terrain == B_TERRAIN_MISTY && AI_IsBattlerGrounded(target))
            return -95;
        if (!weSurviveTurn && !meFirst)
            return -65;
        *outStatusDisrupt = oppSwitches ? 45 : 65;
        return baseEff;
    }

    if (ef == EFFECT_LEECH_SEED)
    {
        if (foeMon->volLeechSeed || foeMon->volSubstitute
         || foeMon->types[0] == TYPE_GRASS || foeMon->types[1] == TYPE_GRASS
         || foeBel->ability == ABILITY_MAGIC_BOUNCE || foeBel->ability == ABILITY_GOOD_AS_GOLD
         || foeBel->ability == ABILITY_LIQUID_OOZE || foeBel->ability == ABILITY_MAGIC_GUARD)
            return -90;
        *outStatusDisrupt = 50;
        *outHeal = 25;
        return baseEff;
    }

    // Taunt & Encore & Haze
    if (ef == EFFECT_TAUNT)
    {
        if (foeMon->volTaunt || foeBel->ability == ABILITY_OBLIVIOUS || foeBel->ability == ABILITY_GOOD_AS_GOLD || foeBel->ability == ABILITY_AROMA_VEIL)
            return -90;
        *outStatusDisrupt = (foeBel->orient[ORIENT_SETUP] >= 60 || foeBel->orient[ORIENT_TECHNICAL] >= 60) ? 60 : 25;
        return baseEff;
    }
    if (ef == EFFECT_ENCORE)
    {
        if (foeMon->volEncore || gLastMoves[target] == MOVE_NONE || gLastMoves[target] == MOVE_UNAVAILABLE || !meFirst)
            return -85;
        if (IsBattleMoveStatus(gLastMoves[target]))
        {
            *outStatusDisrupt = 70;
            return baseEff;
        }
        return -15;
    }
    if (ef == EFFECT_HAZE)
    {
        s32 foePositiveStages = 0;
        u32 s;
        for (s = 0; s < 5; s++)
            if (foeMon->boosts[s] > DEFAULT_STAT_STAGE)
                foePositiveStages += (foeMon->boosts[s] - DEFAULT_STAT_STAGE);
        if (foePositiveStages >= 2)
        {
            *outStatusDisrupt = foePositiveStages * 30;
            return 45;
        }
        return -80;
    }

    // Stat-changing status moves (Swords Dance, Dragon Dance, Iron Defense, Amnesia, Nasty Plot, Calm Mind, Growl, Scary Face, etc.)
    if (mv->isStatus
     && (ef == EFFECT_STAT_CHANGE || ef == EFFECT_GROWTH || ef == EFFECT_CURSE
      || ef == EFFECT_AUTOTOMIZE || ef == EFFECT_NO_RETREAT || ef == EFFECT_CLANGOROUS_SOUL
      || ef == EFFECT_TAKE_HEART || ef == EFFECT_TIDY_UP || ef == EFFECT_BELLY_DRUM
      || ef == EFFECT_DEFENSE_CURL))
    {
        const struct MoveInfo *info = &gMovesInfo[act->move];
        if (info->target == TARGET_USER || ef == EFFECT_CURSE || ef == EFFECT_GROWTH || ef == EFFECT_NO_RETREAT
         || ef == EFFECT_CLANGOROUS_SOUL || ef == EFFECT_TAKE_HEART || ef == EFFECT_TIDY_UP || ef == EFFECT_BELLY_DRUM)
        {
            const struct AdditionalEffect *add = GetMoveAdditionalEffectById(act->move, 0);
            s32 curBoosts = 0;
            s32 maxRelevantBoost = 0;
            u32 s;
            if (myMon->ability == ABILITY_CONTRARY)
                return -90;
            for (s = 0; s < 5; s++)
            {
                if (myMon->boosts[s] > DEFAULT_STAT_STAGE)
                    curBoosts += (myMon->boosts[s] - DEFAULT_STAT_STAGE);
            }
            // A self Speed boost only pays if we are currently outsped: once we
            // move first there is nothing left to fix (the contract test is
            // explicit about this: "AI will increase speed if it is slower").
            if (add != NULL && add->moveEffect == MOVE_EFFECT_STAT_PLUS && add->speed > 0
             && myMon->boosts[2] < DEFAULT_STAT_STAGE + 6)
            {
                u32 mySpd = NdEffectiveSpeed(&sSearch.obs, me, myMon->stats[2], myMon->ability, myMon->item);
                u32 foeSpd2 = NdEffectiveSpeed(&sSearch.obs, sSearch.primaryFoe, foeBel->stats[2], foeBel->ability, foeBel->item);
                if (NdStrikesFirst(0, mySpd, 0, foeSpd2))
                    return -55; // Already faster: a Speed boost is a wasted turn
                maxRelevantBoost = max(maxRelevantBoost,
                    (s32)myMon->boosts[2] - (s32)DEFAULT_STAT_STAGE);
                // One +2 boost doubles Speed, so this flip is a decisive tempo
                // swing rather than a marginal stat gain.
                if ((u64)mySpd * 2 >= (u64)foeSpd2)
                    *outStatusDisrupt += 50;
            }
            if (add != NULL)
            {
                if (add->attack > 0 && myMon->boosts[0] - DEFAULT_STAT_STAGE > maxRelevantBoost)
                    maxRelevantBoost = myMon->boosts[0] - DEFAULT_STAT_STAGE;
                if (add->defense > 0 && myMon->boosts[1] - DEFAULT_STAT_STAGE > maxRelevantBoost)
                    maxRelevantBoost = myMon->boosts[1] - DEFAULT_STAT_STAGE;
                if (add->speed > 0 && myMon->boosts[2] - DEFAULT_STAT_STAGE > maxRelevantBoost)
                    maxRelevantBoost = myMon->boosts[2] - DEFAULT_STAT_STAGE;
                if (add->spAtk > 0 && myMon->boosts[3] - DEFAULT_STAT_STAGE > maxRelevantBoost)
                    maxRelevantBoost = myMon->boosts[3] - DEFAULT_STAT_STAGE;
                if (add->spDef > 0 && myMon->boosts[4] - DEFAULT_STAT_STAGE > maxRelevantBoost)
                    maxRelevantBoost = myMon->boosts[4] - DEFAULT_STAT_STAGE;
            }
            if (ef == EFFECT_BELLY_DRUM && hpPctMe <= 55)
                return -95;
            if (ef == EFFECT_CLANGOROUS_SOUL && hpPctMe <= 35)
                return -95;
            if (curBoosts >= 4 || maxRelevantBoost >= 4 || foeBel->ability == ABILITY_UNAWARE)
                return -65; // Already at +4 or vs Unaware: stop setting up and attack!
            if (dmgTaken * 2 >= hpMe && !oppSwitches)
                return -55; // Too threatened to spend a turn boosting
            // Only skip setup when a KO is already guaranteed without it. A
            // median-roll KO that a boost would make certain is not a reason to
            // stop boosting (Body Press after Iron Defense is exactly this case).
            if (sSearch.activeHkoOut <= 1 && !oppSwitches
             && sSearch.activeMinHkoOut <= 1)
                return -40; // Guaranteed OHKO available: take it instead of a greedy setup
            // Value tracks the headroom left on the boosted stat rather than the
            // turn count: a second boost to +4 is still worth a turn, and the
            // contract tests assert exactly that ("stop setting up at +4").
            {
                s32 headroom = 4 - maxRelevantBoost;
                if (headroom < 0)
                    headroom = 0;
                s32 threatGain = NdSelfBoostDamageGain(add);
                *outSetup = oppSwitches ? 75 : (45 + headroom * 8);
                // Boosting is free when the best believed hit cannot 2HKO us;
                // that is precisely when the stock AI invests a turn.
                if (dmgTaken * 2 < hpMe && !oppSwitches)
                    *outSetup += 30;
                *outSetup += threatGain; // Boosting that raises our own damage
                if (*outSetup > 110)
                    *outSetup = 110;
            }
            return baseEff;
        }
        else
        {
            // Foe stat-lowering status move (Growl, Tail Whip, Leer, Scary Face, Charm, Fake Tears, Confide, Sand Attack)
            const struct AdditionalEffect *add = GetMoveAdditionalEffectById(act->move, 0);
            bool32 moldBrk = (myMon->ability == ABILITY_MOLD_BREAKER || myMon->ability == ABILITY_TERAVOLT || myMon->ability == ABILITY_TURBOBLAZE || gMovesInfo[act->move].ignoresTargetAbility);
            enum Ability fAb = moldBrk ? ABILITY_NONE : foeBel->ability;
            s32 foeDrops = (DEFAULT_STAT_STAGE - foeMon->boosts[0]) + (DEFAULT_STAT_STAGE - foeMon->boosts[1])
                         + (DEFAULT_STAT_STAGE - foeMon->boosts[2]) + (DEFAULT_STAT_STAGE - foeMon->boosts[3])
                         + (DEFAULT_STAT_STAGE - foeMon->boosts[4]);
            if (foeMon->volSubstitute || fAb == ABILITY_CLEAR_BODY || fAb == ABILITY_WHITE_SMOKE || fAb == ABILITY_FULL_METAL_BODY
             || fAb == ABILITY_GOOD_AS_GOLD || fAb == ABILITY_CONTRARY || fAb == ABILITY_DEFIANT || fAb == ABILITY_COMPETITIVE
             || fAb == ABILITY_MAGIC_BOUNCE
             || (foeBel->item != ITEM_NONE && GetItemHoldEffect(foeBel->item) == HOLD_EFFECT_CLEAR_AMULET)
             || (add != NULL && add->accuracy > 0 && (fAb == ABILITY_KEEN_EYE || fAb == ABILITY_MINDS_EYE || fAb == ABILITY_ILLUMINATE))
             || (add != NULL && add->attack > 0 && (fAb == ABILITY_HYPER_CUTTER || fAb == ABILITY_FLOWER_VEIL))
             || (add != NULL && add->defense > 0 && fAb == ABILITY_BIG_PECKS)
             || foeDrops >= 2)
                return -90;
            if (add != NULL && !add->self && add->moveEffect == MOVE_EFFECT_STAT_MINUS && add->speed > 0)
            {
                if (!meFirst && (u32)myMon->stats[2] * 2 >= (u32)foeBel->stats[2])
                {
                    *outStatusDisrupt = 45;
                    return 25; // Speed drop flips turn order!
                }
                return -25;
            }
            if (add != NULL && !add->self && add->moveEffect == MOVE_EFFECT_STAT_MINUS
             && (add->attack >= 2 || add->defense >= 2 || add->spAtk >= 2 || add->spDef >= 2))
            {
                *outStatusDisrupt = 28;
                return 12;
            }
            if (sSearch.activeHkoOut <= 4)
                return -35; // Prefer dealing real damage over 1-stage Growl/Leer/Confide
            *outStatusDisrupt = 15;
            return 0;
        }
    }

    // Damaging moves with secondary/additional effects (stat boosts/drops, drain/absorb, flinch, status)
    if (!mv->isStatus)
    {
        u32 nAdd = gMovesInfo[act->move].numAdditionalEffects;
        u32 k;
        bool32 sheerForceSkip = (myMon->ability == ABILITY_SHEER_FORCE && MoveIsAffectedBySheerForce(act->move));
        bool32 moldBrk = (myMon->ability == ABILITY_MOLD_BREAKER || myMon->ability == ABILITY_TERAVOLT || myMon->ability == ABILITY_TURBOBLAZE || gMovesInfo[act->move].ignoresTargetAbility);
        enum Ability fAb = moldBrk ? ABILITY_NONE : foeBel->ability;
        bool32 foeBlocksSecondary = (fAb == ABILITY_SHIELD_DUST)
            || (foeBel->item != ITEM_NONE && GetItemHoldEffect(foeBel->item) == HOLD_EFFECT_COVERT_CLOAK)
            || foeMon->volSubstitute;
        if (act->move == MOVE_ORDER_UP)
        {
            if (gBattleStruct->battlerState[me].commanderSpecies != SPECIES_NONE && !sheerForceSkip)
                *outSetup += 22;
        }
        for (k = 0; k < nAdd; k++)
        {
            const struct AdditionalEffect *add = GetMoveAdditionalEffectById(act->move, k);
            u32 chance;
            if (add == NULL)
                continue;
            chance = (add->chance == 0) ? 100 : add->chance;
            if (myMon->ability == ABILITY_SERENE_GRACE && add->chance > 0)
                chance = min(100u, chance * 2u);

            if (add->moveEffect == MOVE_EFFECT_ABSORB)
            {
                u32 pct = add->argument.absorbPercentage ? add->argument.absorbPercentage : 50;
                s32 drained = (min(dmgDealt, foeMon->hp) * (s32)pct) / 100;
                if (fAb == ABILITY_LIQUID_OOZE)
                {
                    *outHeal -= min(65, (drained * 100) / maxHpMe);
                }
                else if (hpPctMe < 98 || (!meFirst && dmgTaken > 0))
                {
                    *outHeal += min(65, (drained * 100) / maxHpMe);
                }
                continue;
            }

            if (sheerForceSkip && !add->sheerForceOverride)
                continue;

            if (add->self)
            {
                bool32 isPlus = (add->moveEffect == MOVE_EFFECT_STAT_PLUS);
                bool32 isMinus = (add->moveEffect == MOVE_EFFECT_STAT_MINUS);
                if (myMon->ability == ABILITY_CONTRARY)
                {
                    bool32 tmp = isPlus;
                    isPlus = isMinus;
                    isMinus = tmp;
                }
                if (isPlus)
                {
                    *outSetup += 10 + (s32)chance / 5;
                }
                else if (isMinus)
                {
                    enum HoldEffect myHe = (myMon->item != ITEM_NONE) ? GetItemHoldEffect(myMon->item) : HOLD_EFFECT_NONE;
                    if (myHe != HOLD_EFFECT_WHITE_HERB && myHe != HOLD_EFFECT_EJECT_PACK && myMon->ability != ABILITY_CLEAR_BODY && myMon->ability != ABILITY_WHITE_SMOKE)
                    {
                        // A drop that does not convert a KO costs the rest of the
                        // game (Overheat, Draco Meteor, Superpower, Close Combat).
                        *outSetup -= 16;
                    }
                }
            }
            else
            {
                if (foeBlocksSecondary && add->chance > 0)
                    continue;
                if (add->moveEffect == MOVE_EFFECT_STAT_MINUS || add->moveEffect == MOVE_EFFECT_STAT_PLUS)
                {
                    bool32 lowersFoe = (add->moveEffect == MOVE_EFFECT_STAT_MINUS);
                    if (fAb == ABILITY_CONTRARY)
                        lowersFoe = !lowersFoe;
                    if (!lowersFoe || fAb == ABILITY_DEFIANT || fAb == ABILITY_COMPETITIVE)
                    {
                        if (dmgDealt < foeMon->hp)
                            *outStatusDisrupt -= 20;
                    }
                    else if (fAb != ABILITY_CLEAR_BODY && fAb != ABILITY_WHITE_SMOKE && fAb != ABILITY_FULL_METAL_BODY
                          && (foeBel->item == ITEM_NONE || GetItemHoldEffect(foeBel->item) != HOLD_EFFECT_CLEAR_AMULET)
                          && dmgDealt < foeMon->hp)
                    {
                        if (add->speed > 0 && !meFirst)
                            *outStatusDisrupt += 14 + (s32)chance / 5;
                        else if (add->attack > 0 || add->spAtk > 0 || add->defense > 0 || add->spDef > 0 || add->speed > 0 || add->accuracy > 0)
                            *outStatusDisrupt += 8 + (s32)chance / 6;
                    }
                }
                else if (add->moveEffect == MOVE_EFFECT_FLINCH && meFirst && fAb != ABILITY_INNER_FOCUS && dmgDealt < foeMon->hp)
                {
                    *outStatusDisrupt += (s32)chance / 4;
                }
                else if ((add->moveEffect == MOVE_EFFECT_BURN || add->moveEffect == MOVE_EFFECT_PARALYSIS
                       || add->moveEffect == MOVE_EFFECT_POISON || add->moveEffect == MOVE_EFFECT_TOXIC
                       || add->moveEffect == MOVE_EFFECT_FREEZE_OR_FROSTBITE)
                      && foeMon->status1 == 0 && fAb != ABILITY_GUTS && fAb != ABILITY_PURIFYING_SALT && fAb != ABILITY_COMATOSE
                      && dmgDealt < foeMon->hp)
                {
                    *outStatusDisrupt += (s32)chance / 5;
                }
            }
        }
    }

    // Pivot moves (U-turn, Volt Switch, Flip Turn, Parting Shot, Baton Pass, Shed Tail, Teleport)
    if (ef == EFFECT_HIT_ESCAPE || ef == EFFECT_PARTING_SHOT || ef == EFFECT_BATON_PASS || ef == EFFECT_SHED_TAIL || ef == EFFECT_TELEPORT)
    {
        if (myMon->partyAlive <= 1)
            return mv->isStatus ? -95 : 0;
        if (!sSearch.activeWins1v1 || oppSwitches
         || (myMon->ability == ABILITY_REGENERATOR && hpPctMe <= 75)
         || (foeMon->hp == foeMon->maxHp && foeBel->item != ITEM_NONE && GetItemHoldEffect(foeBel->item) == HOLD_EFFECT_FOCUS_SASH))
            *outFieldAsset += 38;
        return mv->isStatus ? baseEff : 16;
    }

    // Throat Chop (and other sound-blocking effects): worth it when the foe's
    // best believed damaging move is a sound move.
    if (MoveHasAdditionalEffect(act->move, MOVE_EFFECT_THROAT_CHOP) && !mv->isStatus)
    {
        u32 s;
        u16 bestSound = 0, bestAny = 0;
        for (s = 0; s < MAX_MON_MOVES; s++)
        {
            u16 m2 = foeBel->moves[s];
            if (m2 == MOVE_NONE || IsBattleMoveStatus(m2))
                continue;
            if (IsSoundMove(m2))
                bestSound = max(bestSound, gMovesInfo[m2].power);
            bestAny = max(bestAny, gMovesInfo[m2].power);
        }
        if (bestSound != 0 && bestSound >= bestAny)
            *outStatusDisrupt += 35;
    }

    // Knock Off bonus when opponent holds a removable item
    if (ef == EFFECT_KNOCK_OFF && (!foeMon->itemKnown || foeMon->item != ITEM_NONE))
        *outStatusDisrupt += 22;

    // For damaging moves (!mv->isStatus), AI_CalcDamage already computes the exact variable
    // base power and priority. Do not add static effect table values on top of raw damage,
    // except for explicit post-damage drawbacks or guaranteed turn-1 flinch / hazard side effects.
    if (!mv->isStatus)
    {
        s32 dmgBonus = 0;
        enum HoldEffect myHe = (myMon->item != ITEM_NONE) ? GetItemHoldEffect(myMon->item) : HOLD_EFFECT_NONE;
        enum HoldEffect foeHe = (foeBel->item != ITEM_NONE) ? GetItemHoldEffect(foeBel->item) : HOLD_EFFECT_NONE;

        // Contact chip penalty against Rocky Helmet / Rough Skin / Iron Barbs
        if (gMovesInfo[act->move].makesContact
         && myMon->ability != ABILITY_LONG_REACH && myMon->ability != ABILITY_MAGIC_GUARD && myHe != HOLD_EFFECT_PROTECTIVE_PADS
         && (foeHe == HOLD_EFFECT_ROCKY_HELMET || foeBel->ability == ABILITY_ROUGH_SKIN || foeBel->ability == ABILITY_IRON_BARBS))
        {
            dmgBonus -= 14;
        }

        // Avoid thawing a frozen/frostbitten target with a non-KO, non-super-effective thawing move
        if ((foeMon->status1 & (STATUS1_FREEZE | STATUS1_FROSTBITE))
         && (gMovesInfo[act->move].thawsUser || gMovesInfo[act->move].type == TYPE_FIRE)
         && dmgDealt < foeMon->hp
         && (mv->targetCount == 0 || mv->effectiveness[0] < UQ_4_12(2.0)))
        {
            dmgBonus -= 45;
        }

        // Recoil moves (Double-Edge, Flare Blitz, Brave Bird, Wood Hammer, Head Smash, Wild Charge, Wave Crash)
        if ((ef == EFFECT_RECOIL || ef == EFFECT_RECOIL_IF_MISS || ef == EFFECT_MAX_HP_50_RECOIL || ef == EFFECT_CHLOROBLAST)
         && myMon->ability != ABILITY_ROCK_HEAD && myMon->ability != ABILITY_MAGIC_GUARD)
        {
            u32 recPct = gMovesInfo[act->move].argument.recoilPercentage ? gMovesInfo[act->move].argument.recoilPercentage : 33;
            s32 recDmg = (ef == EFFECT_MAX_HP_50_RECOIL || ef == EFFECT_CHLOROBLAST)
                ? (maxHpMe + 1) / 2
                : max(1, (min(dmgDealt, foeMon->hp) * (s32)recPct) / 100);
            s32 remHp = hpMe - ((meFirst && dmgDealt >= foeMon->hp) ? 0 : dmgTaken);
            if (recDmg >= remHp && (foeMon->partyAlive > 1 || dmgDealt < foeMon->hp))
                return -75; // Recoil KOs our own mon!
            dmgBonus -= 12;
        }

        // Self stat drops that do not convert a KO cost the rest of the game
        // (Overheat, Draco Meteor, Superpower, Close Combat, Leaf Storm).
        if (dmgDealt < foeMon->hp
         && MoveHasAdditionalEffectSelf(mv->move, MOVE_EFFECT_STAT_MINUS))
        {
            if (myMon->ability != ABILITY_CONTRARY && myMon->ability != ABILITY_CLEAR_BODY
             && myMon->ability != ABILITY_WHITE_SMOKE && myHe != HOLD_EFFECT_WHITE_HERB)
                dmgBonus -= 26;
        }

        // Rampage lock-in (Outrage, Thrash, Petal Dance) slight preference for non-locking equal move
        if (MoveHasAdditionalEffectSelf(mv->move, MOVE_EFFECT_THRASH))
            dmgBonus -= 6;
        if (ef == EFFECT_FIRST_TURN_ONLY && IsBattlersFirstTurn(me))
            return 35 + dmgBonus; // Fake Out turn 1 flinch + free chip
        if (ef == EFFECT_FELL_STINGER && dmgDealt >= foeMon->hp)
            return 45 + dmgBonus; // +3 Atk on KO
        if (ef == EFFECT_PURSUIT && dmgDealt >= foeMon->hp)
            return 25 + dmgBonus;
        if (ef == EFFECT_STONE_AXE && !IsHazardOnSide(foeSide, HAZARDS_STEALTH_ROCK) && foeMon->partyAlive > 1)
            return 35 + dmgBonus;
        if (ef == EFFECT_CEASELESS_EDGE && gSideTimers[foeSide].spikesAmount < 3 && foeMon->partyAlive > 1)
            return 32 + dmgBonus;
        if (ef == EFFECT_RAPID_SPIN || ef == EFFECT_TIDY_UP)
            return ((*outFieldAsset > 0) ? 30 : 0) + dmgBonus;
        // Two-turn attacks (Solar Beam, Phantom Force, Fly, Dig, Dive, Bounce, Sky Attack, Meteor Beam)
        // take 2 turns to deal dmgDealt unless holding Power Herb or weather-skipped!
        if (ef == EFFECT_TWO_TURNS_ATTACK || ef == EFFECT_SEMI_INVULNERABLE
         || (ef == EFFECT_SOLAR_BEAM && !(obs->weather & B_WEATHER_SUN)))
        {
            bool32 hasPowerHerb = (myHe == HOLD_EFFECT_POWER_HERB);
            if (!hasPowerHerb)
                return -38 + dmgBonus;
        }
        // Recharge moves (Hyper Beam, Giga Impact, Blast Burn, Frenzy Plant, Hydro Cannon)
        // forfeit next turn; penalize heavily when not KOing, and still prefer non-recharge KOs when foe has bench mons!
        if (MoveHasAdditionalEffectSelf(mv->move, MOVE_EFFECT_RECHARGE))
            return ((dmgDealt < foeMon->hp) ? -45 : (foeMon->partyAlive > 1 ? -18 : -6)) + dmgBonus;
        if (ef == EFFECT_BIDE)
            return -65;
        if (ef == EFFECT_REFLECT_DAMAGE && (dmgTaken == 0 || dmgTaken >= hpMe))
            return -60;
        if (ef == EFFECT_FUTURE_SIGHT)
            return -28;
        if (ef == EFFECT_FOCUS_PUNCH && !oppSwitches)
        {
            // The punch only lands if the foe does not attack. Judge that from
            // whether the believed set contains a damaging move at all, not
            // from the sampled column's damage (a status column is not proof
            // that the foe will not attack).
            u32 s;
            bool32 theyAttack = (dmgTaken > 0);
            for (s = 0; s < MAX_MON_MOVES && !theyAttack; s++)
            {
                if (s < ND_MAX_OPP_COLS && foeBel->moves[s] != MOVE_NONE
                 && !IsBattleMoveStatus(foeBel->moves[s]))
                    theyAttack = TRUE;
            }
            if (theyAttack)
                return -65;
        }
        if ((ef == EFFECT_SUCKER_PUNCH || ef == EFFECT_UPPER_HAND) && oppSwitches)
            return -55;
        if (ef == EFFECT_UPPER_HAND)
        {
            // Upper Hand only works on a priority move the user has actually
            // seen this battle.
            enum Move last = gLastMoves[sSearch.primaryFoe];
            bool32 seenPriority = (last != MOVE_NONE && last != MOVE_UNAVAILABLE
                                && GetMovePriority(last) > 0);
            if (!seenPriority)
                return -70;
        }
        if (ef == EFFECT_OHKO)
            return (dmgDealt >= foeMon->hp) ? 0 : -45;
        return dmgBonus;
    }

    return baseEff;
}

// Populates sFeatures[0..15] for (myAction = act, beliefParticle = pIdx, oppCol = oppCol).
static void NdComputeCellFeatures(const struct NdAction *act, u8 pIdx, u8 oppCol, u64 flags)
{
    const struct AiDistillObs *obs = &sSearch.obs;
    u8 me = obs->battler;
    u8 foe = (act->kind == 0 && act->target != me && act->target < obs->battlersCount) ? act->target : sSearch.primaryFoe;
    const struct AiDistillMonObs *myMon = &obs->mons[me];
    const struct AiDistillMonObs *foeMon = &obs->mons[foe];
    const struct NdBeliefMon *foeBel = &sSearch.particles[pIdx];
    bool32 oppSwitches = (oppCol >= foeBel->moveCount);
    u32 i;
    s32 dmgDealt = 0, dmgTaken = 0;
    s32 hpMe = myMon->hp, maxHpMe = max(1, (s32)myMon->maxHp);
    s32 hpFoe = foeMon->hp, maxHpFoe = max(1, (s32)foeMon->maxHp);
    s32 ko = 0, faster = 0, sweepMe = 0, sweepThem = 0;
    s32 setupVal = 0, statusVal = 0, healVal = 0, effectVal = 0, orientVal = 0, fieldVal = 0, switchVal = 0;
    s32 myCov = sSearch.myTeamCoverage;
    s32 theirCov = sSearch.theirTeamCoverage;
    s32 aliveDiff = ((s32)myMon->partyAlive - (s32)foeMon->partyAlive) * 50
                  + ((s32)sSearch.myAnswersToActive - (s32)sSearch.theirAnswersToActive) * 20;
    u32 mySpd = NdEffectiveSpeed(obs, me, myMon->stats[2], myMon->ability, myMon->item);
    u32 foeSpd = NdEffectiveSpeed(obs, foe, foeBel->stats[2], foeBel->ability, foeBel->item);
    s32 myPri = 0;
    s32 foePri = (!oppSwitches && oppCol < ND_MAX_OPP_COLS) ? sSearch.oppColPriority[pIdx][oppCol] : 0;
    bool32 meFirst;

    memset(sFeatures, 0, sizeof(sFeatures));

    if (act->kind == 0 && act->target != me && obs->doubles && IsBattlerAlly(act->target, me))
    {
        // Ally-aimed support row: the value is the partner's benefit, and the
        // opponent's action does not change it much (they cannot stop a buff).
        s32 support = NdAllySupportValue(act->move, act->target);
        memset(sFeatures, 0, sizeof(sFeatures));
        sFeatures[0]  = (s16)max(-100, min(100, sSearch.myTeamCoverage));
        sFeatures[1]  = (s16)max(-100, min(100, sSearch.theirTeamCoverage));
        sFeatures[2]  = (s16)(((s32)obs->mons[me].partyAlive - (s32)obs->mons[sSearch.primaryFoe].partyAlive) * 50 / 2);
        sFeatures[3]  = (s16)max(-140, min(140, support));
        sFeatures[9]  = (s16)max(-100, min(100, support));
        sFeatures[12] = (s16)max(-120, min(120, support));
        sFeatures[15] = 0; // No switch cost: we stay on the field
        return;
    }

    if (act->kind == 0)
    {
        const struct AiDistillMoveObs *mv = &obs->moves[act->slot];
        u8 acc = 100;
        u32 roll = 0;
        u32 minRoll = 0;
        s32 myImmediateHeal = 0;
        s32 hpBeforeHit;

        myPri = (s32)mv->priority;
        if (myPri > 128) // signed priority stored in u16
            myPri = (s16)mv->priority;
        meFirst = oppSwitches ? TRUE : NdStrikesFirst(myPri, mySpd, foePri, foeSpd);

        for (i = 0; i < mv->targetCount; i++)
        {
            if (mv->targets[i] == foe)
            {
                acc = mv->accuracy[i] > 0 ? min(100, mv->accuracy[i]) : 100;
                minRoll = mv->dmgMin[i];
                // AI_FLAG_PREFER_HIGHEST_DAMAGE_MOVE (and RISKY) evaluate raw peak
                // damage: no accuracy discount, because the contract under those
                // flags is "take the biggest number regardless of the hit rate".
                if (flags & (AI_FLAG_PREFER_HIGHEST_DAMAGE_MOVE | AI_FLAG_RISKY))
                    acc = 100;
                if (flags & AI_FLAG_RISKY)
                    roll = mv->dmgMax[i];
                else if (flags & AI_FLAG_CONSERVATIVE)
                    roll = mv->dmgMin[i];
                else
                    roll = mv->dmgMedian[i];
                if (pIdx > 0 && roll > 0)
                {
                    u8 defIdx = (mv->category == DAMAGE_CATEGORY_SPECIAL && mv->effect != EFFECT_PSYSHOCK) ? 4 : 1;
                    u32 baseDef = max(1u, (u32)sSearch.particles[0].stats[defIdx]);
                    u32 partDef = max(1u, (u32)foeBel->stats[defIdx]);
                    roll = (roll * baseDef) / partDef;
                    minRoll = (minRoll * baseDef) / partDef;
                }
                if (!mv->isStatus && roll > 0
                 && foeBel->ability != ABILITY_BATTLE_ARMOR && foeBel->ability != ABILITY_SHELL_ARMOR
                 && !gMovesInfo[mv->move].alwaysCriticalHit)
                {
                    u32 critStage = GetMoveCriticalHitStage(mv->move)
                        + (myMon->ability == ABILITY_SUPER_LUCK ? 1u : 0u)
                        + (myMon->volFocusEnergy ? 2u : 0u)
                        + ((myMon->item != ITEM_NONE && GetItemHoldEffect(myMon->item) == HOLD_EFFECT_SCOPE_LENS) ? 1u : 0u);
                    if (critStage == 1)
                        roll = (roll * 106u) / 100u;
                    else if (critStage == 2)
                        roll = (roll * 125u) / 100u;
                }
                dmgDealt = (s32)(roll * acc / 100);
                break;
            }
        }
        if (mv->isStatus)
            dmgDealt = 0;
        if (oppSwitches && dmgDealt > 0)
            dmgDealt = (dmgDealt * 65) / 100; // incoming switch-in usually resists more than active mon

        if (mv->isStatus
         && (mv->effect == EFFECT_RESTORE_HP || mv->effect == EFFECT_SOFTBOILED || mv->effect == EFFECT_ROOST
          || mv->effect == EFFECT_MORNING_SUN || mv->effect == EFFECT_SYNTHESIS || mv->effect == EFFECT_MOONLIGHT
          || mv->effect == EFFECT_SHORE_UP || mv->effect == EFFECT_STRENGTH_SAP || mv->effect == EFFECT_REST
          || mv->effect == EFFECT_LIFE_DEW || mv->effect == EFFECT_JUNGLE_HEALING))
        {
            myImmediateHeal = (mv->effect == EFFECT_REST) ? (maxHpMe - hpMe) : (maxHpMe / 2);
        }
        else if (!mv->isStatus && dmgDealt > 0 && foeBel->ability != ABILITY_LIQUID_OOZE)
        {
            const struct AdditionalEffect *add0 = GetMoveAdditionalEffectById(act->move, 0);
            if (add0 != NULL && add0->moveEffect == MOVE_EFFECT_ABSORB)
            {
                u32 pct = add0->argument.absorbPercentage ? add0->argument.absorbPercentage : 50;
                myImmediateHeal = max(1, (min(dmgDealt, hpFoe) * (s32)pct) / 100);
            }
        }

        // Incoming damage from opponent column
        if (!oppSwitches && oppCol < ND_MAX_OPP_COLS)
            dmgTaken = sSearch.oppColDmgToActive[pIdx][oppCol];

        hpBeforeHit = meFirst ? min(maxHpMe, hpMe + myImmediateHeal) : hpMe;

        // Turn-order interaction:
        // 1. If we move first and OHKO the opponent, they faint before attacking!
        if (meFirst && dmgDealt >= hpFoe && hpFoe > 0 && !oppSwitches)
        {
            bool32 foeSturdy = (hpFoe == maxHpFoe)
                && ((foeBel->ability == ABILITY_STURDY && sSearch.rules.sturdyGen >= GEN_5)
                 || (foeBel->item != ITEM_NONE && GetItemHoldEffect(foeBel->item) == HOLD_EFFECT_FOCUS_SASH));
            if (!foeSturdy)
            {
                dmgTaken = 0;
                ko = 115;
                if ((flags & AI_FLAG_TRY_TO_FAINT) && ((s32)(minRoll * acc / 100) >= hpFoe) && acc >= 100)
                    ko += 16;
                else if (acc >= 100)
                    ko += 6;
                theirCov = max(0, theirCov - 35);
                aliveDiff += 50;
            }
            else
            {
                dmgDealt = hpFoe - 1;
                ko = 55;
            }
        }
        // 2. If opponent moves first and OHKOs us, our move NEVER executes!
        else if (!meFirst && dmgTaken >= hpMe && hpMe > 0 && mv->effect != EFFECT_PROTECT)
        {
            bool32 mySturdy = (hpMe == maxHpMe)
                && ((myMon->ability == ABILITY_STURDY && sSearch.rules.sturdyGen >= GEN_5)
                 || (myMon->item != ITEM_NONE && GetItemHoldEffect(myMon->item) == HOLD_EFFECT_FOCUS_SASH));
            if (!mySturdy)
            {
                // Discount our move's expected damage rather than zeroing it so we still pick
                // our strongest attack if the foe misses, low-rolls, uses status, or switches!
                dmgDealt = (dmgDealt * 45) / 100;
                myImmediateHeal = 0;
                ko = -110;
                myCov = max(0, myCov - 35);
                aliveDiff -= 50;
            }
            else
            {
                dmgTaken = hpMe - 1;
            }
        }
        else
        {
            // Both act: check slow KO or 2HKO threshold conversion
            if (dmgDealt >= hpFoe && hpFoe > 0)
            {
                ko += 90;
                if ((flags & AI_FLAG_TRY_TO_FAINT) && ((s32)(minRoll * acc / 100) >= hpFoe) && acc >= 100)
                    ko += 16;
                else if (acc >= 100)
                    ko += 6;
                theirCov = max(0, theirCov - 25);
            }
            else if (dmgDealt * 2 >= hpFoe && hpFoe > 0)
            {
                // Both moves need the same number of hits: raw damage decides,
                // exactly as the stock comparison orders them. Priority only
                // earns extra credit when it converts a KO (the branches above).
                ko += 25;
            }
            if (dmgTaken >= hpBeforeHit && hpMe > 0)
            {
                ko -= 95;
                myCov = max(0, myCov - 30);
                aliveDiff -= 40;
                myImmediateHeal = 0;
            }
            else if (myImmediateHeal > 0)
            {
                s32 hpEnd = min(maxHpMe, (meFirst ? hpBeforeHit - dmgTaken : hpMe - dmgTaken + myImmediateHeal));
                if (meFirst && hpMe <= dmgTaken && hpBeforeHit > dmgTaken)
                    ko += 55; // Fast heal/absorb saved us from fainting this turn!
                else if (hpMe <= dmgTaken * 2 && hpEnd > dmgTaken)
                    ko += 35; // Heal/absorb pulled us out of 2HKO range!
            }
        }

        effectVal = NdContextualMoveEffectAndTactics(act, pIdx, oppCol, meFirst, dmgDealt, dmgTaken,
                                                     &setupVal, &statusVal, &healVal, &fieldVal);
        if (myImmediateHeal == 0 && healVal > 0 && dmgTaken >= hpBeforeHit)
            healVal = 0;
        if (myImmediateHeal > 0 && ((meFirst && hpBeforeHit > dmgTaken) || (!meFirst && hpMe > dmgTaken)))
        {
            s32 hpEnd = min(maxHpMe, (meFirst ? hpBeforeHit - dmgTaken : hpMe - dmgTaken + myImmediateHeal));
            dmgTaken = max(0, hpMe - hpEnd);
        }
        if (mv->effect == EFFECT_PROTECT && myMon->volProtectUses == 0 && effectVal > 0)
            dmgTaken = 0;
        faster = meFirst ? 60 : -60;
        if (myPri > 0 && !NdStrikesFirst(0, mySpd, foePri, foeSpd)
         && (dmgDealt > 0 || effectVal > 0 || statusVal > 0 || setupVal > 0 || healVal > 0))
            faster = 85; // Priority flipped turn order from slower to faster with a real action!
        else if (myPri < 0)
            faster = -75;
        if (statusVal >= 25 && (mv->effect == EFFECT_STAT_CHANGE || mv->effect == EFFECT_NON_VOLATILE_STATUS
                             || mv->effect == EFFECT_STAT_CHANGE_ON_STATUS || mv->effect == EFFECT_TOXIC_THREAD))
        {
            const struct AdditionalEffect *add = GetMoveAdditionalEffectById(act->move, 0);
            if ((add && !add->self && add->speed > 0 && add->speed < DEFAULT_STAT_STAGE)
             || GetMoveNonVolatileStatus(act->move) == MOVE_EFFECT_PARALYSIS
             || mv->effect == EFFECT_STAT_CHANGE_ON_STATUS || mv->effect == EFFECT_TOXIC_THREAD)
            {
                if (!meFirst && mySpd * 2 >= foeSpd)
                    faster += 45; // Speed drop / paralysis flips next turn's speed order!
            }
        }

        // Enforce hard penalty when a move fails or is illegal/redundant on the current board
        if (effectVal <= -80)
        {
            dmgDealt = 0;
            ko -= 90;
            faster = -90;
            setupVal = -60;
            statusVal = -60;
        }

        // Orientation preservation: if active mon is our sole answer and is about to die without taking a KO, penalize staying in
        orientVal = (sSearch.myOrient.orient[ORIENT_SWEEPER] * hpMe) / max(1, maxHpMe * 3);
        if (sSearch.activeIsSoleAnswer && dmgTaken >= hpMe && ko < 80)
            orientVal -= 45;
    }
    else
    {
        // Switch action to bench slot `act->bench`
        const struct NdBenchEval *be = &sSearch.bench[act->bench];
        struct Pokemon *party = GetBattlerParty(me);
        struct Pokemon *inc = &party[act->bench];
        u16 def = (u16)GetMonData(inc, MON_DATA_DEF);
        u16 spd = (u16)GetMonData(inc, MON_DATA_SPDEF);
        u16 incSpecies = (u16)GetMonData(inc, MON_DATA_SPECIES);
        enum Ability incAb = GetMonAbility(inc);
        enum Type incT1 = gSpeciesInfo[incSpecies].types[0];
        enum Type incT2 = gSpeciesInfo[incSpecies].types[1];
        s32 hpPctActive = (myMon->hp * 100) / max(1, (s32)myMon->maxHp);
        bool32 smartSw = (flags & AI_FLAG_SMART_SWITCHING) != 0;
        bool32 hasBoosts = (myMon->boosts[0] > DEFAULT_STAT_STAGE || myMon->boosts[2] > DEFAULT_STAT_STAGE || myMon->boosts[3] > DEFAULT_STAT_STAGE);
        bool32 mustEscape = (myMon->volPerishTimer == 1)
                         || (myMon->volYawn && hpPctActive >= 50)
                         || (sSearch.activeHkoOut >= 6 && myMon->volEncore);
        bool32 activeImmuneLocked = (sSearch.activeHkoOut >= 8);
        bool32 activeWalled = !sSearch.activeWins1v1 && (sSearch.activeHkoOut >= 5) && !hasBoosts;
        bool32 activeDoomed = smartSw && !sSearch.activeWins1v1 && !hasBoosts
            && !NdStrikesFirst(0, mySpd, 0, foeSpd)
            && (sSearch.activeHkoIn == 1)
            && (sSearch.activeHkoOut >= 3);

        hpMe = max(1, (s32)be->hpAfterHazards);
        maxHpMe = max(1, (s32)be->maxHp);
        meFirst = FALSE; // Switching forfeits our attack on Turn 1
        faster = -25;

        // Incoming attack from opponent column `oppCol` hits the incoming bench mon `act->bench`!
        if (!oppSwitches && oppCol < foeBel->moveCount)
        {
            u16 oppMv = foeBel->moves[oppCol];
            u16 foeAtk = (u16)NdApplyStatStage(foeBel->stats[0], foeMon->boosts[0]);
            u16 foeSpa = (u16)NdApplyStatStage(foeBel->stats[3], foeMon->boosts[3]);
            if (incAb == ABILITY_INTIMIDATE && foeBel->ability != ABILITY_CLEAR_BODY && foeBel->ability != ABILITY_DEFIANT)
                foeAtk = (foeAtk * 2) / 3;
            dmgTaken = NdFastMoveDamage(oppMv, (u8)foeMon->level, foeAtk, foeSpa,
                                        foeMon->types[0], foeMon->types[1], foeBel->ability,
                                        def, spd, incT1, incT2, incAb);
        }
        else
        {
            dmgTaken = 0;
        }

        if (dmgTaken >= hpMe || be->hpAfterHazards == 0)
        {
            ko = -125; // Bench mon gets KO'd on switch-in!
            myCov = max(0, myCov - 40);
            aliveDiff -= 60;
            dmgTaken = hpMe;
            faster = -80;
            switchVal = -120;
        }
        else if (activeImmuneLocked && be->hkoOut <= 4 && (s32)be->bestDmgIn * 100 < hpMe * 60)
        {
            // Choice-locked or completely walled into 0-damage move: switch out immediately!
            ko = 35;
            myCov = min(100, myCov + 30);
            theirCov = max(0, theirCov - 25);
            faster = be->fasterThanFoe ? 25 : -10;
            switchVal = 100 + (be->matchupScore / 3);
        }
        else if (mustEscape && be->wins1v1 && (s32)be->bestDmgIn * 100 < hpMe * 45)
        {
            ko = 30;
            myCov = min(100, myCov + 25);
            theirCov = max(0, theirCov - 25);
            faster = be->fasterThanFoe ? 20 : -15;
            switchVal = 90 + (be->matchupScore / 3);
        }
        else if ((activeWalled || activeDoomed)
              && be->wins1v1 && be->hkoOut <= 3
              && (s32)be->bestDmgIn * 100 < hpMe * 38
              && be->matchupScore >= sSearch.activeMatchupScore + 35)
        {
            ko = 30;
            myCov = min(100, myCov + 25);
            theirCov = max(0, theirCov - 25);
            faster = be->fasterThanFoe ? 20 : -15;
            switchVal = 85 + (be->matchupScore - sSearch.activeMatchupScore) / 2;
            if (myMon->ability == ABILITY_REGENERATOR && hpPctActive <= 70)
                healVal = 30;
        }
        else
        {
            // Default: stay in and attack rather than giving opponent a free hit!
            ko = -125;
            myCov = max(0, myCov - 40);
            aliveDiff -= 60;
            dmgTaken = hpMe;
            faster = -80;
            switchVal = -120;
        }
    }

    // Sweep path counts
    if (meFirst && (dmgDealt >= hpFoe || sSearch.activeHkoOut <= 2))
        sweepMe++;
    if (!meFirst && (dmgTaken >= hpMe || sSearch.activeHkoIn <= 2))
        sweepThem++;
    if (foeMon->boosts[0] > DEFAULT_STAT_STAGE || foeMon->boosts[3] > DEFAULT_STAT_STAGE)
        sweepThem++;

    // Gimmick asset
    if (obs->usableGimmick != GIMMICK_NONE)
        fieldVal += 15;

    {
        s32 effDmgDealt = oppSwitches ? dmgDealt : min(dmgDealt, hpFoe);
        sFeatures[0]  = (s16)myCov;
        sFeatures[1]  = (s16)theirCov; // positive; weight gAiDistillWeights[1] is negative
        sFeatures[2]  = (s16)max(-150, min(150, aliveDiff));
        sFeatures[3]  = (s16)max(-140, min(140, ko));
        sFeatures[4]  = (s16)(hpFoe > 0 ? min(100, (effDmgDealt * 100) / hpFoe) + min(25, (effDmgDealt * 25) / maxHpFoe) : 0);
        sFeatures[5]  = (s16)(hpMe > 0 ? min(100, (dmgTaken * 100) / hpMe) : 0); // positive; weight gAiDistillWeights[5] is negative
        sFeatures[6]  = (s16)max(-100, min(100, faster));
        sFeatures[7]  = (s16)(sweepMe * 25);
    }
    sFeatures[8]  = (s16)(sweepThem * 25); // positive; weight gAiDistillWeights[8] is negative
    sFeatures[9]  = (s16)max(-100, min(100, setupVal));
    sFeatures[10] = (s16)max(-100, min(100, statusVal));
    sFeatures[11] = (s16)max(-100, min(100, healVal));
    sFeatures[12] = (s16)max(-120, min(120, effectVal));
    sFeatures[13] = (s16)max(-100, min(100, orientVal));
    sFeatures[14] = (s16)max(-100, min(100, fieldVal));
    sFeatures[15] = (s16)max(-120, min(120, switchVal));
}

// ---------------------------------------------------------------------------
// Selective Depth on Forcing Lines (Phase 2) & Multi-Turn Duel Rollout (Phase 4)
// ---------------------------------------------------------------------------

// Evaluates Turn 2 continuation value for forcing lines (setup-into-Turn-2-KO,
// speed-control-into-Turn-2-KO, or switch-in-into-Turn-2-1v1).
static void NdRefineForcingRow(u8 rowIdx)
{
    const struct NdAction *act = &sSearch.myActions[rowIdx];
    const struct AiDistillObs *obs = &sSearch.obs;
    u8 me = obs->battler;
    u8 foe = sSearch.primaryFoe;
    const struct AiDistillMonObs *myMon = &obs->mons[me];
    const struct AiDistillMonObs *foeMon = &obs->mons[foe];
    const struct NdBeliefMon *foeBel = &sSearch.particles[0];
    u32 j;

    if (act->kind == 1)
    {
        // Switch-in forcing line: after bench mon enters on Turn 1 and takes column j's hit,
        // simulate Turn 2 exchange between bench mon and active opponent.
        const struct NdBenchEval *be = &sSearch.bench[act->bench];
        if (!be->valid || be->hpAfterHazards == 0)
            return;
        for (j = 0; j < sSearch.nOppCols; j++)
        {
            s32 colDmg = (j < foeBel->moveCount) ? (s32)be->bestDmgIn : 0;
            s32 hpT2 = (s32)be->hpAfterHazards - colDmg;
            s32 bonus = 0;
            if (hpT2 <= 0)
            {
                bonus = -45;
            }
            else if (be->bestDmgOut >= foeMon->hp && (be->fasterThanFoe || hpT2 > colDmg))
            {
                bonus = 35; // Switch-in survives entry hit and KOs on Turn 2!
            }
            else if (be->fasterThanFoe && be->bestDmgOut * 2 >= foeMon->hp && hpT2 > colDmg * 2)
            {
                bonus = 20;
            }
            sSearch.payoff[rowIdx][j] = (s16)max(-30000, min(30000, (s32)sSearch.payoff[rowIdx][j] + bonus));
        }
        return;
    }

    // Move action forcing lines:
    // (a) Setup move (Swords Dance / Dragon Dance / Nasty Plot / Shell Smash / Trailblaze / Flame Charge)
    // (b) Speed drop / Paralysis move (Rock Tomb / Mud Shot / Icy Wind / Thunder Wave)
    // (c) 2HKO race with Turn-2 priority finisher
    {
        const struct AiDistillMoveObs *mv = &obs->moves[act->slot];
        enum BattleMoveEffects ef = mv->effect;
        bool32 isBoost = (ef == EFFECT_STAT_CHANGE || ef == EFFECT_GROWTH || ef == EFFECT_NO_RETREAT
                       || ef == EFFECT_CLANGOROUS_SOUL || ef == EFFECT_TIDY_UP || ef == EFFECT_AUTOTOMIZE);
        u16 bestBaseDmg = 0;
        u16 bestPriDmg = 0;
        u32 m;

        for (m = 0; m < MAX_MON_MOVES; m++)
        {
            const struct AiDistillMoveObs *m2 = &obs->moves[m];
            if (!m2->usable || m2->isStatus || m2->targetCount == 0)
                continue;
            if (m2->dmgMedian[0] > bestBaseDmg)
                bestBaseDmg = m2->dmgMedian[0];
            if (m2->priority > 0 && m2->priority < 128 && m2->dmgMedian[0] > bestPriDmg)
                bestPriDmg = m2->dmgMedian[0];
        }

        for (j = 0; j < sSearch.nOppCols; j++)
        {
            s32 dmgInT1 = (j < ND_MAX_OPP_COLS) ? (s32)sSearch.oppColDmgToActive[0][j] : 0;
            s32 dmgOutT1 = (!mv->isStatus && mv->targetCount > 0) ? (s32)mv->dmgMedian[0] : 0;
            s32 hpMeT2 = (s32)myMon->hp - dmgInT1;
            s32 hpFoeT2 = (s32)foeMon->hp - dmgOutT1;
            s32 bonus = 0;

            if (hpMeT2 > 0 && hpFoeT2 > 0)
            {
                // Turn 2 priority finisher check: if our Turn 1 attack puts foe into Turn 2 priority KO range!
                if (bestPriDmg >= hpFoeT2 && bestBaseDmg < foeMon->hp)
                    bonus += 32;

                // Setup-into-Turn-2-sweep check: if boosting on Turn 1 lets us outspeed & OHKO on Turn 2
                if (isBoost && mv->isStatus)
                {
                    s32 boostedDmgT2 = ((s32)bestBaseDmg * 3) / 2;
                    if (boostedDmgT2 >= hpFoeT2 && bestBaseDmg < hpFoeT2 && hpMeT2 > dmgInT1)
                        bonus += 38;
                    else if (hpMeT2 <= dmgInT1 && myMon->stats[2] < foeBel->stats[2])
                        bonus -= 40; // Boost fails because opponent KOs us on Turn 2 before we can use the boost
                }
            }
            if (bonus != 0)
                sSearch.payoff[rowIdx][j] = (s16)max(-30000, min(30000, (s32)sSearch.payoff[rowIdx][j] + bonus));
        }
    }
}

// Multi-turn endgame / duel simulator (Phase 4, unlocked at +3 s budget tier):
// Simulates up to 4 turns of the post-Turn-1 1v1 exchange including end-of-turn
// weather/burn/poison/toxic/Leech Seed/Leftovers residuals and carried boosts.
static void NdRunEndgameDuelRollout(u8 rowIdx)
{
    const struct NdAction *act = &sSearch.myActions[rowIdx];
    const struct AiDistillObs *obs = &sSearch.obs;
    u8 me = obs->battler;
    u8 foe = sSearch.primaryFoe;
    const struct AiDistillMonObs *myMon = &obs->mons[me];
    const struct AiDistillMonObs *foeMon = &obs->mons[foe];
    const struct NdBeliefMon *foeBel = &sSearch.particles[0];
    u16 bestMyFollowDmg = 0;
    u32 m, j;

    for (m = 0; m < MAX_MON_MOVES; m++)
    {
        const struct AiDistillMoveObs *m2 = &obs->moves[m];
        if (m2->usable && !m2->isStatus && m2->targetCount > 0 && m2->dmgMedian[0] > bestMyFollowDmg)
            bestMyFollowDmg = m2->dmgMedian[0];
    }
    if (act->kind == 1 && sSearch.bench[act->bench].valid)
        bestMyFollowDmg = sSearch.bench[act->bench].bestDmgOut;

    for (j = 0; j < sSearch.nOppCols; j++)
    {
        s32 myHp = (act->kind == 1) ? (s32)sSearch.bench[act->bench].hpAfterHazards : (s32)myMon->hp;
        s32 myMax = (act->kind == 1) ? max(1, (s32)sSearch.bench[act->bench].maxHp) : max(1, (s32)myMon->maxHp);
        s32 foeHp = (s32)foeMon->hp;
        s32 foeMax = max(1, (s32)foeMon->maxHp);
        s32 foeMoveDmg = (j < ND_MAX_OPP_COLS)
            ? ((act->kind == 1) ? (s32)sSearch.bench[act->bench].bestDmgIn : (s32)sSearch.oppColDmgToActive[0][j])
            : 0;
        s32 myTurn1Dmg = (act->kind == 0 && !obs->moves[act->slot].isStatus && obs->moves[act->slot].targetCount > 0)
            ? (s32)obs->moves[act->slot].dmgMedian[0] : 0;
        s32 myFollow = (s32)bestMyFollowDmg;
        bool32 meFaster = (act->kind == 1)
            ? (sSearch.bench[act->bench].fasterThanFoe != 0)
            : NdStrikesFirst(obs->moves[act->slot].priority, myMon->stats[2], 0, foeBel->stats[2]);
        s32 foeResidual = 0, myResidual = 0;
        u32 t;

        if (foeMon->status1 & (STATUS1_POISON | STATUS1_BURN | STATUS1_TOXIC_POISON))
            foeResidual += foeMax / 8;
        if (foeMon->volLeechSeed)
        {
            foeResidual += foeMax / 8;
            myResidual -= foeMax / 8;
        }
        if (myMon->status1 & (STATUS1_POISON | STATUS1_BURN | STATUS1_TOXIC_POISON))
            myResidual += myMax / 8;
        if (myMon->item != ITEM_NONE && GetItemHoldEffect(myMon->item) == HOLD_EFFECT_LEFTOVERS)
            myResidual -= myMax / 16;

        if (act->kind == 0 && obs->moves[act->slot].isStatus)
        {
            enum BattleMoveEffects ef = obs->moves[act->slot].effect;
            if (ef == EFFECT_STAT_CHANGE || ef == EFFECT_GROWTH || ef == EFFECT_TIDY_UP)
                myFollow = (myFollow * 3) / 2;
            else if (ef == EFFECT_NON_VOLATILE_STATUS && foeMon->status1 == 0)
                foeResidual += foeMax / 8;
        }

        // Simulate Turns 1..3
        for (t = 0; t < 3 && myHp > 0 && foeHp > 0; t++)
        {
            s32 dMy = (t == 0) ? myTurn1Dmg : myFollow;
            if (meFaster)
            {
                foeHp -= dMy;
                if (foeHp <= 0)
                    break;
                myHp -= foeMoveDmg;
            }
            else
            {
                myHp -= foeMoveDmg;
                if (myHp <= 0)
                    break;
                foeHp -= dMy;
            }
            if (myHp > 0 && foeHp > 0)
            {
                myHp = min(myMax, myHp - myResidual);
                foeHp = min(foeMax, foeHp - foeResidual);
            }
        }

        {
            s32 myEndPct = max(0, (myHp * 100) / myMax);
            s32 foeEndPct = max(0, (foeHp * 100) / foeMax);
            s32 duelDelta = (myEndPct - foeEndPct) / 4;
            if (foeHp <= 0 && myHp > 0)
                duelDelta += 22;
            else if (myHp <= 0 && foeHp > 0)
                duelDelta -= 22;
            sSearch.payoff[rowIdx][j] = (s16)max(-30000, min(30000, (s32)sSearch.payoff[rowIdx][j] + duelDelta));
        }
    }
}

// ---------------------------------------------------------------------------
// Simultaneous-Move Matrix Game Solver (Regret Matching RM+ & Risk Functional)
// ---------------------------------------------------------------------------

static void NdNormalizePayoffFromParticles(void)
{
    u32 i, j;
    u32 wSum = max(1u, (u32)sSearch.weightAccum);

    for (i = 0; i < sSearch.nMy; i++)
    {
        for (j = 0; j < sSearch.nOppCols; j++)
            sSearch.payoff[i][j] = (s16)(sSearch.payoffAccum[i][j] / (s32)wSum);
    }
}

static void NdInitMatrixSolver(void)
{
    u32 i, j, i2;
    u32 nMy = sSearch.nMy;
    u32 nOpp = max(1u, (u32)sSearch.nOppCols);
    u32 priorSum = 0;

    NdNormalizePayoffFromParticles();

    // Mark strictly dominated rows (keep at least 1 move and 1 switch un-dominated)
    memset(sSearch.dominated, 0, sizeof(sSearch.dominated));
    for (i = 0; i < nMy; i++)
    {
        for (i2 = 0; i2 < nMy; i2++)
        {
            bool32 allBetter = TRUE;
            bool32 strictBetter = FALSE;
            if (i == i2 || sSearch.myActions[i].kind != sSearch.myActions[i2].kind)
                continue;
            for (j = 0; j < nOpp; j++)
            {
                if (sSearch.payoff[i2][j] < sSearch.payoff[i][j] + 8)
                {
                    allBetter = FALSE;
                    break;
                }
                if (sSearch.payoff[i2][j] > sSearch.payoff[i][j] + 18)
                    strictBetter = TRUE;
            }
            if (allBetter && strictBetter)
            {
                sSearch.dominated[i] = 1;
                break;
            }
        }
    }

    // Opponent column prior: higher weight on opponent columns that deal high damage or switch when losing
    for (j = 0; j < nOpp; j++)
    {
        u32 w = 40;
        if (j < sSearch.particles[0].moveCount)
        {
            u16 d = sSearch.oppColDmgToActive[0][j];
            u16 myHp = max(1u, (u32)sSearch.obs.mons[sSearch.battler].hp);
            w += min(160u, ((u32)d * 120u) / myHp);
            if (d >= myHp)
                w += 80;
        }
        else
        {
            // Opponent switch column prior: higher when opponent loses the active 1v1
            w = sSearch.activeWins1v1 ? 75 : 22;
        }
        sSearch.oppPrior[j] = (u16)w;
        priorSum += w;
    }
    if (priorSum == 0)
        priorSum = 1;

    for (j = 0; j < nOpp; j++)
    {
        sSearch.sigmaOpp[j] = (u16)((sSearch.oppPrior[j] * 256u) / priorSum);
        sSearch.regretOpp[j] = sSearch.sigmaOpp[j];
        sSearch.sumSigmaOpp[j] = sSearch.sigmaOpp[j];
    }
    for (i = 0; i < nMy; i++)
    {
        sSearch.sigmaMy[i] = sSearch.dominated[i] ? 0 : (u16)(256u / max(1u, nMy));
        sSearch.regretMy[i] = sSearch.sigmaMy[i];
        sSearch.sumSigmaMy[i] = sSearch.sigmaMy[i];
    }
}

static void NdUpdateBestFromSolver(void)
{
    u32 i, j;
    u32 nMy = sSearch.nMy;
    u32 nOpp = max(1u, (u32)sSearch.nOppCols);
    u32 oppSum = 0, mySum = 0;
    s32 posAdvantage = (s32)sSearch.myTeamCoverage - (s32)sSearch.theirTeamCoverage
                     + ((s32)sSearch.obs.mons[sSearch.battler].partyAlive - (s32)sSearch.obs.mons[sSearch.primaryFoe].partyAlive) * 20;
    s32 bestVal = -0x7FFFFFFF;
    u8 bestIdx = 0;

    for (j = 0; j < nOpp; j++)
        oppSum += sSearch.sumSigmaOpp[j];
    if (oppSum == 0)
        oppSum = 1;

    for (i = 0; i < nMy; i++)
        mySum += sSearch.sumSigmaMy[i];
    if (mySum == 0)
        mySum = 1;

    for (i = 0; i < nMy; i++)
    {
        s32 expVal = 0;
        s32 minVal = 0x7FFFFFFF;
        s32 maxVal = -0x7FFFFFFF;
        s32 finalVal;

        for (j = 0; j < nOpp; j++)
        {
            s32 cell = sSearch.payoff[i][j];
            u32 wOpp = (sSearch.sumSigmaOpp[j] * 256u) / oppSum;
            expVal += cell * (s32)wOpp;
            if (cell < minVal)
                minVal = cell;
            if (cell > maxVal)
                maxVal = cell;
        }
        expVal /= 256;

        // Position-dependent risk functional (Smogon meta study §6.2 Layer E):
        // - When ahead or AI_FLAG_CONSERVATIVE: blend in worst-case column payoff (protect win path).
        // - When behind or AI_FLAG_RISKY: blend in upside column payoff (play to outs).
        if ((sSearch.flags & AI_FLAG_CONSERVATIVE) || posAdvantage >= 25)
            finalVal = (expVal * 3 + minVal) / 4;
        else if ((sSearch.flags & AI_FLAG_RISKY) || posAdvantage <= -25)
            finalVal = (expVal * 3 + maxVal) / 4;
        else
            finalVal = (expVal * 7 + minVal) / 8;

        sSearch.actionScore[i] = finalVal;
        sSearch.mixProb[i] = (u8)((sSearch.sumSigmaMy[i] * 255u) / mySum);

        if (finalVal > bestVal)
        {
            bestVal = finalVal;
            bestIdx = (u8)i;
        }
    }
    sSearch.bestActionIdx = bestIdx;
}

static void NdStepRegretMatching(void)
{
    u32 i, j;
    u32 nMy = sSearch.nMy;
    u32 nOpp = max(1u, (u32)sSearch.nOppCols);
    s32 rowVal[ND_MAX_ACTIONS];
    s32 colVal[ND_MAX_OPP_COLS];
    s32 gameValMy = 0, gameValOpp = 0;
    u32 rSumMy = 0, rSumOpp = 0;

    if (nMy == 0)
        return;

    // 1. Row expected values against current sigmaOpp
    for (i = 0; i < nMy; i++)
    {
        s32 v = 0;
        for (j = 0; j < nOpp; j++)
            v += (s32)sSearch.payoff[i][j] * (s32)sSearch.sigmaOpp[j];
        rowVal[i] = v / 256;
        gameValMy += rowVal[i] * (s32)sSearch.sigmaMy[i];
    }
    gameValMy /= 256;

    // 2. Column expected values for opponent (zero-sum with prior anchor) against current sigmaMy
    for (j = 0; j < nOpp; j++)
    {
        s32 v = 0;
        for (i = 0; i < nMy; i++)
            v += -(s32)sSearch.payoff[i][j] * (s32)sSearch.sigmaMy[i];
        colVal[j] = v / 256 + ((s32)sSearch.oppPrior[j] / 4);
        gameValOpp += colVal[j] * (s32)sSearch.sigmaOpp[j];
    }
    gameValOpp /= 256;

    // 3. RM+ positive regret updates
    for (i = 0; i < nMy; i++)
    {
        if (sSearch.dominated[i])
        {
            sSearch.regretMy[i] = 0;
            continue;
        }
        {
            s32 r = (s32)sSearch.regretMy[i] + (rowVal[i] - gameValMy);
            sSearch.regretMy[i] = (u32)max(1, r);
            rSumMy += sSearch.regretMy[i];
        }
    }
    for (j = 0; j < nOpp; j++)
    {
        s32 r = (s32)sSearch.regretOpp[j] + (colVal[j] - gameValOpp);
        sSearch.regretOpp[j] = (u32)max(4, r);
        rSumOpp += sSearch.regretOpp[j];
    }

    // 4. Normalize next strategies and accumulate average strategy
    if (rSumMy == 0)
        rSumMy = 1;
    if (rSumOpp == 0)
        rSumOpp = 1;

    for (i = 0; i < nMy; i++)
    {
        sSearch.sigmaMy[i] = (u16)((sSearch.regretMy[i] * 256u) / rSumMy);
        sSearch.sumSigmaMy[i] += sSearch.sigmaMy[i];
    }
    for (j = 0; j < nOpp; j++)
    {
        // Anchor opponent strategy with 25% prior so opponent model stays realistic
        u16 rmSig = (u16)((sSearch.regretOpp[j] * 256u) / rSumOpp);
        sSearch.sigmaOpp[j] = (u16)((rmSig * 3u + sSearch.oppPrior[j]) / 4u);
        sSearch.sumSigmaOpp[j] += sSearch.sigmaOpp[j];
    }

    sSearch.stats.regretItersDone++;
    NdUpdateBestFromSolver();
}

// Accumulates belief particle `pIdx` into `sSearch.payoffAccum[i][j]`.
static void NdAccumulateParticle(u8 pIdx)
{
    u8 me = sSearch.battler;
    u8 foe = sSearch.primaryFoe;
    struct NdBeliefMon *bel = &sSearch.particles[pIdx];
    u32 i, j;
    u8 nCols;

    if (pIdx > 0)
        NdBuildBeliefParticle(bel, foe, me, pIdx);

    for (j = 0; j < bel->moveCount && j < ND_MAX_OPP_COLS; j++)
    {
        u16 mv = bel->moves[j];
        s32 rawDmg = 0;
        sSearch.oppColMove[pIdx][j] = mv;
        sSearch.oppColPriority[pIdx][j] = (mv != MOVE_NONE && mv < MOVES_COUNT_ALL) ? gMovesInfo[mv].priority : 0;
        if (pIdx == 0 && (sSearch.flags & AI_FLAG_OMNISCIENT) && j < MAX_MON_MOVES && gBattleMons[foe].moves[j] == mv)
        {
            struct SimulatedDamage sim = gAiLogicData->simulatedDmg[foe][me][j];
            enum BattleMoveEffects ef = GetMoveEffect(mv);
            u32 acc = GetMoveAccuracy(mv);
            if (sSearch.flags & AI_FLAG_RISKY)
                rawDmg = sim.minimum;
            else if (sSearch.flags & AI_FLAG_CONSERVATIVE)
                rawDmg = sim.maximum;
            else
                rawDmg = sim.median;
            if (ef == EFFECT_OHKO)
                acc = 25;
            else if (ef == EFFECT_TWO_TURNS_ATTACK || ef == EFFECT_SEMI_INVULNERABLE || ef == EFFECT_FUTURE_SIGHT || ef == EFFECT_BIDE)
                acc = 50;
            else if (acc == 0 || acc > 100)
                acc = 100;
            rawDmg = (rawDmg * (s32)acc) / 100;
        }
        else if (pIdx == 0)
        {
            rawDmg = NdDamageUnderBelief(mv, foe, me, foe, bel);
        }
        else
        {
            // Fast belief particle damage scaling / evaluation
            u32 k;
            bool32 matched = FALSE;
            for (k = 0; k < sSearch.particles[0].moveCount && k < ND_MAX_OPP_COLS; k++)
            {
                if (sSearch.oppColMove[0][k] == mv)
                {
                    u8 atkIdx = IsBattleMoveSpecial(mv) ? 3 : 0;
                    u32 baseAtk = max(1u, (u32)sSearch.particles[0].stats[atkIdx]);
                    u32 partAtk = max(1u, (u32)bel->stats[atkIdx]);
                    rawDmg = ((s32)sSearch.oppColDmgToActive[0][k] * (s32)partAtk) / (s32)baseAtk;
                    matched = TRUE;
                    break;
                }
            }
            if (!matched)
            {
                const struct AiDistillMonObs *myObs = &sSearch.obs.mons[me];
                const struct AiDistillMonObs *foeObs = &sSearch.obs.mons[foe];
                u16 foeAtk = (u16)NdApplyStatStage(bel->stats[0], foeObs->boosts[0]);
                u16 foeSpa = (u16)NdApplyStatStage(bel->stats[3], foeObs->boosts[3]);
                u16 myDef  = (u16)NdApplyStatStage(myObs->stats[1], myObs->boosts[1]);
                u16 mySpd  = (u16)NdApplyStatStage(myObs->stats[4], myObs->boosts[4]);
                rawDmg = NdFastMoveDamage(mv, foeObs->level, foeAtk, foeSpa,
                                          foeObs->types[0], foeObs->types[1], bel->ability,
                                          myDef, mySpd, myObs->types[0], myObs->types[1], myObs->ability);
            }
        }
        if (!(sSearch.flags & AI_FLAG_OMNISCIENT) && !(bel->knownMask & (1u << j)))
            rawDmg = (rawDmg * 72) / 100; // Discount unrevealed move prior uncertainty
        sSearch.oppColDmgToActive[pIdx][j] = (u16)max(0, rawDmg);
    }
    nCols = bel->moveCount;
    if (nCols == 0)
    {
        // Opponent has no moves revealed/believed: synthesize a canonical STAB attack column
        sSearch.oppColMove[pIdx][0] = MOVE_TACKLE;
        sSearch.oppColPriority[pIdx][0] = 0;
        sSearch.oppColDmgToActive[pIdx][0] = (u16)max(15, (s32)sSearch.obs.mons[me].maxHp / 4);
        nCols = 1;
    }
    // Add opponent switch column if opponent has bench mons
    if (sSearch.obs.mons[foe].partyAlive > 1 && nCols < ND_MAX_OPP_COLS)
    {
        sSearch.oppColMove[pIdx][nCols] = MOVE_NONE;
        sSearch.oppColPriority[pIdx][nCols] = 6;
        sSearch.oppColDmgToActive[pIdx][nCols] = 0;
        nCols++;
    }
    if (nCols > sSearch.nOppCols)
        sSearch.nOppCols = nCols;

    if (pIdx == 0)
        NdRecomputeTeamCoverageSummary();

    for (i = 0; i < sSearch.nMy; i++)
    {
        for (j = 0; j < sSearch.nOppCols; j++)
        {
            s32 cellVal;
            NdComputeCellFeatures(&sSearch.myActions[i], pIdx, (u8)j, sSearch.flags);
            cellVal = NdScore(sFeatures);
            sSearch.payoffAccum[i][j] += cellVal * (s32)bel->weight;
        }
    }

    sSearch.weightAccum += bel->weight;
    sSearch.nParticlesDone++;
    sSearch.stats.particlesDone = sSearch.nParticlesDone;
}

// ---------------------------------------------------------------------------
// Candidate Action Generation
// ---------------------------------------------------------------------------

static void NdBuildActions(enum BattlerId battler, u64 flags)
{
    u32 i, t;
    struct Pokemon *party;
    enum BattlerId in1, in2;
    bool32 canSwitch;
    u32 nonAceSwitches = 0;

    sSearch.nMy = 0;
    sSearch.nSwitch = 0;

    for (i = 0; i < MAX_MON_MOVES && sSearch.nMy < ND_MAX_ACTIONS; i++)
    {
        const struct AiDistillMoveObs *mv = &sSearch.obs.moves[i];
        if (mv->move == MOVE_NONE || !mv->usable)
            continue;
        if (mv->isStatus || mv->targetCount == 0)
        {
            enum MoveTarget mTarget = AI_GetBattlerMoveTargetType(battler, mv->move);
            u8 tgt = sSearch.primaryFoe;
            if ((mTarget == TARGET_ALLY || mTarget == TARGET_USER_OR_ALLY)
             && sSearch.obs.doubles && IsBattlerAlive(GetPartnerBattler(battler)))
                tgt = GetPartnerBattler(battler);
            sSearch.myActions[sSearch.nMy].kind = 0;
            sSearch.myActions[sSearch.nMy].slot = (u8)i;
            sSearch.myActions[sSearch.nMy].target = tgt;
            sSearch.myActions[sSearch.nMy].bench = 0;
            sSearch.myActions[sSearch.nMy].move = mv->move;
            sSearch.nMy++;
            // A move that can be aimed at either side gets a second row aimed at
            // the partner. Doubles synergy (Purify, Power/Guard Split, Skill Swap,
            // After You, Beat Up, Coaching, Spicy Extract, Gear Up, Magnetic Flux,
            // Flower Shield, Dragon Cheer, Entrainment) only exists if that row
            // exists to be scored.
            if (sSearch.obs.doubles && IsBattlerAlive(GetPartnerBattler(battler))
             && tgt != GetPartnerBattler(battler) && sSearch.nMy < ND_MAX_ACTIONS
             && NdAllyTargetMove(mv->move))
            {
                sSearch.myActions[sSearch.nMy].kind = 0;
                sSearch.myActions[sSearch.nMy].slot = (u8)i;
                sSearch.myActions[sSearch.nMy].target = GetPartnerBattler(battler);
                sSearch.myActions[sSearch.nMy].bench = 0;
                sSearch.myActions[sSearch.nMy].move = mv->move;
                sSearch.nMy++;
            }
        }
        else
        {
            for (t = 0; t < mv->targetCount; t++)
            {
                if (!CanTargetBattler(battler, mv->targets[t], mv->move))
                    continue;
                sSearch.myActions[sSearch.nMy].kind = 0;
                sSearch.myActions[sSearch.nMy].slot = (u8)i;
                sSearch.myActions[sSearch.nMy].target = mv->targets[t];
                sSearch.myActions[sSearch.nMy].bench = 0;
                sSearch.myActions[sSearch.nMy].move = mv->move;
                sSearch.nMy++;
                if (sSearch.nMy >= ND_MAX_ACTIONS)
                    break;
            }
        }
    }

    // Check if mid-battle switching is allowed
    if (flags & AI_FLAG_SEQUENCE_SWITCHING)
        return;
    if (!(gBattleTypeFlags & BATTLE_TYPE_TRAINER))
        return;
    canSwitch = !IsBattlerTrapped(sSearch.primaryFoe, battler)
             && !(gBattleMons[battler].volatiles.wrapped)
             && !(gBattleMons[battler].volatiles.escapePrevention)
             && !(gBattleMons[battler].volatiles.root)
             && !(gFieldStatuses & STATUS_FIELD_FAIRY_LOCK);
    if (!canSwitch)
        return;

    GetActiveBattlerIds(battler, &in1, &in2);
    party = GetBattlerParty(battler);

    for (i = 0; i < AI_DISTILL_PARTY_SIZE; i++)
    {
        if (i == sSearch.obs.mons[battler].partyIndex)
            continue;
        if (!IsValidForBattle(&party[i]))
            continue;
        if (IsPartyMonOnFieldOrChosenToSwitch(battler, i, in1, in2))
            continue;
        if (IsPartyMonPlannedToBeSwitchedInByPartner(i, battler))
            continue;
        if (!IsAceMon(battler, i))
            nonAceSwitches++;
    }

    for (i = 0; i < AI_DISTILL_PARTY_SIZE && sSearch.nMy < ND_MAX_ACTIONS; i++)
    {
        if (i == sSearch.obs.mons[battler].partyIndex)
            continue;
        if (!IsValidForBattle(&party[i]))
            continue;
        if (IsPartyMonOnFieldOrChosenToSwitch(battler, i, in1, in2))
            continue;
        if (IsPartyMonPlannedToBeSwitchedInByPartner(i, battler))
            continue;
        if (nonAceSwitches > 0 && IsAceMon(battler, i))
            continue;
        sSearch.myActions[sSearch.nMy].kind = 1;
        sSearch.myActions[sSearch.nMy].slot = 0;
        sSearch.myActions[sSearch.nMy].target = battler;
        sSearch.myActions[sSearch.nMy].bench = (u8)i;
        sSearch.myActions[sSearch.nMy].move = MOVE_NONE;
        sSearch.nMy++;
        sSearch.nSwitch++;
    }
}

// ---------------------------------------------------------------------------
// Resumable Anytime Search Public API: SearchBegin / SearchTick / SearchBest
// ---------------------------------------------------------------------------

void AiDistill_SearchBegin(enum BattlerId battler, u64 flags)
{
    u32 hwStart = NdReadHwCycles();
    u32 i;
    u8 foe = GetOppositeBattler(battler);

    if (!IsBattlerAlive(foe))
    {
        for (i = 0; i < gBattlersCount; i++)
        {
            if (i != battler && !IsBattlerAlly(i, battler) && IsBattlerAlive(i))
            {
                foe = (u8)i;
                break;
            }
        }
    }

    memset(&sSearch, 0, sizeof(sSearch));
    sSearch.initialized = 1;
    sSearch.battler = battler;
    sSearch.primaryFoe = foe;
    sSearch.flags = flags;
    sSearch.phase = ND_PHASE_BENCH;
    sSearch.nParticlesTarget = (flags & AI_FLAG_OMNISCIENT) ? 1 : ND_MAX_PARTICLES;

    NdLoadRuleset(&sSearch.rules);
    AiDistill_BuildObservation(&sSearch.obs, battler);
    NdBuildAuxCache();
    NdOrientFromSet(sSearch.myOrient.orient, sSearch.obs.mons[battler].moveIds,
                    MAX_MON_MOVES, sSearch.obs.mons[battler].stats,
                    sSearch.obs.mons[foe].stats[2],
                    sSearch.obs.mons[battler].item,
                    sSearch.obs.mons[battler].ability);

    // Build Particle 0 prior & candidate actions
    NdBuildBeliefParticle(&sSearch.particles[0], foe, battler, 0);
    NdBuildActions(battler, flags);

    if (sSearch.nMy == 0)
    {
        sSearch.phase = ND_PHASE_DONE;
        sSearch.stats.done = 1;
        return;
    }

    // Stage 0 (Instant): accumulate Particle 0 so SearchBest() is immediately valid!
    for (i = 0; i < AI_DISTILL_PARTY_SIZE; i++)
    {
        if (i != sSearch.obs.mons[battler].partyIndex)
            NdEvalBenchCandidate((u8)i);
    }
    NdAccumulateParticle(0);
    NdRecomputeTeamCoverageSummary();
    NdInitMatrixSolver();
    NdUpdateBestFromSolver();

    sSearch.phase = (sSearch.nParticlesTarget > 1) ? ND_PHASE_PARTICLES : ND_PHASE_FORCING_DEPTH;
    sSearch.subIndex = 1;
    sSearch.stats.slicesRun = 1;
    sSearch.stats.virtualCycles = ND_CYC_INIT;
    {
        u32 hwEnd = NdReadHwCycles();
        u32 delta = (hwEnd >= hwStart) ? (hwEnd - hwStart) : 0;
        sSearch.stats.lastSliceHwCycles = delta;
        sSearch.stats.hwCycles += delta;
    }
}

bool32 AiDistill_SearchTick(u32 cycleBudget)
{
    u32 hwStart = NdReadHwCycles();
    u32 sliceVirtual = 0;

    if (!sSearch.initialized || sSearch.phase == ND_PHASE_DONE || sSearch.nMy == 0)
    {
        sSearch.stats.done = 1;
        return TRUE;
    }

    while (sliceVirtual < cycleBudget && sSearch.phase != ND_PHASE_DONE)
    {
        switch (sSearch.phase)
        {
        case ND_PHASE_BENCH:
            NdRecomputeTeamCoverageSummary();
            sSearch.phase = (sSearch.nParticlesDone < sSearch.nParticlesTarget)
                          ? ND_PHASE_PARTICLES : ND_PHASE_FORCING_DEPTH;
            sSearch.subIndex = sSearch.nParticlesDone;
            sliceVirtual += ND_CYC_BENCH_STEP;
            break;

        case ND_PHASE_PARTICLES:
            if (sSearch.subIndex < sSearch.nParticlesTarget)
            {
                NdAccumulateParticle(sSearch.subIndex);
                sSearch.subIndex++;
                NdInitMatrixSolver();
                NdUpdateBestFromSolver();
                sliceVirtual += ND_CYC_PARTICLE_STEP;
            }
            else
            {
                sSearch.phase = ND_PHASE_FORCING_DEPTH;
                sSearch.subIndex = 0;
            }
            break;

        case ND_PHASE_FORCING_DEPTH:
            if (sSearch.subIndex < sSearch.nMy)
            {
                NdRefineForcingRow(sSearch.subIndex);
                sSearch.subIndex++;
                sSearch.stats.depthRolloutsDone++;
                NdUpdateBestFromSolver();
                sliceVirtual += ND_CYC_FORCING_STEP;
            }
            else
            {
                sSearch.phase = ND_PHASE_MATRIX_SOLVE;
                sSearch.subIndex = 0;
            }
            break;

        case ND_PHASE_MATRIX_SOLVE:
            if (sSearch.subIndex < 24)
            {
                NdStepRegretMatching();
                sSearch.subIndex++;
                sliceVirtual += ND_CYC_REGRET_STEP;
            }
            else
            {
                sSearch.phase = ND_PHASE_ENDGAME_DUEL;
                sSearch.subIndex = 0;
            }
            break;

        case ND_PHASE_ENDGAME_DUEL:
            if (sSearch.subIndex < sSearch.nMy)
            {
                NdRunEndgameDuelRollout(sSearch.subIndex);
                sSearch.subIndex++;
                sSearch.stats.depthRolloutsDone++;
                NdStepRegretMatching();
                sliceVirtual += ND_CYC_DUEL_STEP;
            }
            else
            {
                sSearch.phase = ND_PHASE_DONE;
                sSearch.stats.done = 1;
            }
            break;

        default:
            sSearch.phase = ND_PHASE_DONE;
            sSearch.stats.done = 1;
            break;
        }
    }

    sSearch.stats.slicesRun++;
    sSearch.stats.virtualCycles += sliceVirtual;
    {
        u32 hwEnd = NdReadHwCycles();
        u32 delta = (hwEnd >= hwStart) ? (hwEnd - hwStart) : 0;
        sSearch.stats.lastSliceHwCycles = delta;
        sSearch.stats.hwCycles += delta;
    }
    return sSearch.phase == ND_PHASE_DONE;
}

void AiDistill_GetSearchStats(struct AiDistillSearchStats *outStats)
{
    if (outStats == NULL)
        return;
    *outStats = sSearch.stats;
    outStats->leakChecks = sTotalLeakChecks;
    outStats->leakFailures = sTotalLeakFailures;
}

u32 AiDistill_SearchBest(enum BattlerId battler, bool32 *outShouldSwitch, u8 *outSwitchMonId, u8 *outTarget)
{
    u32 i;
    u8 bestIdx;
    const struct NdAction *bestAct;

    if (!sSearch.initialized || sSearch.nMy == 0)
    {
        if (outShouldSwitch) *outShouldSwitch = FALSE;
        if (outSwitchMonId) *outSwitchMonId = PARTY_SIZE;
        if (outTarget) *outTarget = GetOppositeBattler(battler);
        return 0;
    }

    bestIdx = sSearch.bestActionIdx;
    if (bestIdx >= sSearch.nMy)
        bestIdx = 0;
    bestAct = &sSearch.myActions[bestIdx];

    if (bestAct->kind == 1)
    {
        // Switch action chosen: also find the best fallback move index in case switch is blocked
        u8 fallbackSlot = 0;
        s32 bestMoveScore = -0x7FFFFFFF;
        for (i = 0; i < sSearch.nMy; i++)
        {
            if (sSearch.myActions[i].kind == 0 && sSearch.actionScore[i] > bestMoveScore)
            {
                bestMoveScore = sSearch.actionScore[i];
                fallbackSlot = sSearch.myActions[i].slot;
            }
        }
        if (outShouldSwitch) *outShouldSwitch = TRUE;
        if (outSwitchMonId) *outSwitchMonId = bestAct->bench;
        if (outTarget) *outTarget = sSearch.primaryFoe;
        return fallbackSlot;
    }

    if (outShouldSwitch) *outShouldSwitch = FALSE;
    if (outSwitchMonId) *outSwitchMonId = PARTY_SIZE;
    if (outTarget) *outTarget = bestAct->target;
    return bestAct->slot;
}

// ---------------------------------------------------------------------------
// Structural Observation Leak Test (Constraint 4)
// ---------------------------------------------------------------------------

// Re-randomises every unrevealed opponent field `numTrials` times and verifies
// that the student's observation, action scores, mixed strategy, and chosen
// action do not change.
bool32 AiDistill_RunLeakCheck(enum BattlerId battler, u32 numTrials)
{
    u64 flags = gAiThinkingStruct->aiFlags[battler];
    u8 foe = GetOppositeBattler(battler);
    struct BattlePokemon savedFoeMon;
    enum Ability savedLogicAb;
    enum Item savedLogicItem;
    enum HoldEffect savedLogicHe;
    struct SimulatedDamage savedSimDmg[MAX_MON_MOVES];
    struct Sfc32State savedRng;
    static EWRAM_DATA struct AiDistillObs baseObs;
    s32 baseScores[ND_MAX_ACTIONS];
    u8 baseMix[ND_MAX_ACTIONS];
    u8 baseBestIdx, baseNMy;
    u32 trial, i;
    bool32 passed = TRUE;

    if ((flags & AI_FLAG_OMNISCIENT) || !IsBattlerAlive(foe))
        return TRUE;

    // Reference search on actual battle state
    AiDistill_SearchBegin(battler, flags);
    AiDistill_SearchTick(200000u);
    baseObs = sSearch.obs;
    baseBestIdx = sSearch.bestActionIdx;
    baseNMy = sSearch.nMy;
    for (i = 0; i < ND_MAX_ACTIONS; i++)
    {
        baseScores[i] = sSearch.actionScore[i];
        baseMix[i] = sSearch.mixProb[i];
    }

    savedFoeMon = gBattleMons[foe];
    savedLogicAb = gAiLogicData->abilities[foe];
    savedLogicItem = gAiLogicData->items[foe];
    savedLogicHe = gAiLogicData->holdEffects[foe];
    for (i = 0; i < MAX_MON_MOVES; i++)
        savedSimDmg[i] = gAiLogicData->simulatedDmg[battler][foe][i];
    savedRng = gRngValue;

    for (trial = 0; trial < numTrials; trial++)
    {
        u32 seed = 0x9E3779B9u * (trial + 1u) ^ ((u32)gBattleTurnCounter << 8);

        // 1. Re-randomise hidden IV/EV/Nature stats on active opponent
        gBattleMons[foe].attack    = (u16)(30 + ((seed * 17u) % 280u));
        gBattleMons[foe].defense   = (u16)(30 + ((seed * 31u) % 280u));
        gBattleMons[foe].speed     = (u16)(30 + ((seed * 47u) % 280u));
        gBattleMons[foe].spAttack  = (u16)(30 + ((seed * 61u) % 280u));
        gBattleMons[foe].spDefense = (u16)(30 + ((seed * 79u) % 280u));

        // 2. Re-randomise unrevealed opponent moves
        if (!(flags & AI_FLAG_MOVE_OMNISCIENCE))
        {
            for (i = 0; i < MAX_MON_MOVES; i++)
            {
                if (!(baseObs.mons[foe].moveKnownMask & (1u << i)))
                    gBattleMons[foe].moves[i] = (u16)(1 + ((seed + i * 53u) % 400u));
            }
        }

        // 3. Re-randomise unrevealed opponent ability
        if (!baseObs.mons[foe].abilityKnown && !(flags & AI_FLAG_ABILITY_OMNISCIENCE))
        {
            enum Ability randAb = (enum Ability)(1 + ((seed >> 4) % 150u));
            gBattleMons[foe].ability = randAb;
            gAiLogicData->abilities[foe] = randAb;
        }

        // 4. Re-randomise unrevealed opponent item
        if (!baseObs.mons[foe].itemKnown && !(flags & AI_FLAG_ITEM_OMNISCIENCE))
        {
            enum Item randItem = (enum Item)(1 + ((seed >> 8) % 120u));
            gBattleMons[foe].item = randItem;
            gAiLogicData->items[foe] = randItem;
            gAiLogicData->holdEffects[foe] = HOLD_EFFECT_CHOICE_BAND;
        }

        // 5. Dirty gAiLogicData->simulatedDmg to verify student does not peek at it
        for (i = 0; i < MAX_MON_MOVES; i++)
        {
            gAiLogicData->simulatedDmg[battler][foe][i].minimum = (s32)((seed + i * 19u) % 500u);
            gAiLogicData->simulatedDmg[battler][foe][i].median  = (s32)((seed + i * 37u) % 500u);
            gAiLogicData->simulatedDmg[battler][foe][i].maximum = (s32)((seed + i * 73u) % 500u);
        }

        // Re-run search from scratch
        AiDistill_SearchBegin(battler, flags);
        AiDistill_SearchTick(200000u);
        sTotalLeakChecks++;

        if (sSearch.bestActionIdx != baseBestIdx || sSearch.nMy != baseNMy)
        {
            sTotalLeakFailures++;
            passed = FALSE;
        }
        else
        {
            for (i = 0; i < baseNMy; i++)
            {
                if (sSearch.actionScore[i] != baseScores[i] || sSearch.mixProb[i] != baseMix[i])
                {
                    sTotalLeakFailures++;
                    passed = FALSE;
                    break;
                }
            }
        }

        gBattleMons[foe] = savedFoeMon;
        gAiLogicData->abilities[foe] = savedLogicAb;
        gAiLogicData->items[foe] = savedLogicItem;
        gAiLogicData->holdEffects[foe] = savedLogicHe;
        for (i = 0; i < MAX_MON_MOVES; i++)
            gAiLogicData->simulatedDmg[battler][foe][i] = savedSimDmg[i];
        gRngValue = savedRng;
    }

    // Restore canonical search state
    AiDistill_SearchBegin(battler, flags);
    AiDistill_SearchTick(200000u);
    return passed;
}

// ---------------------------------------------------------------------------
// Engine Decision Entry Points
// ---------------------------------------------------------------------------

// Search budget for one decision: one free player-menu frame (~200k real ARM
// cycles) of virtual search cost.
#define ND_DECISION_BUDGET 140000u

void AiDistill_DecideTurn(enum BattlerId battler)
{
    u64 flags = gAiThinkingStruct->aiFlags[battler];
    bool32 shouldSw = FALSE;
    u8 swMon = PARTY_SIZE;
    u8 target = GetOppositeBattler(battler);
    u32 chosenSlot;
    u32 slot, def;
    s32 slotBestRaw[MAX_MON_MOVES];
    s32 maxRaw = -0x7FFFFFFF;

    AiDistill_SearchBegin(battler, flags);
    AiDistill_SearchTick(ND_DECISION_BUDGET);

    chosenSlot = AiDistill_SearchBest(battler, &shouldSw, &swMon, &target);

    // Map student action scores to engine move scores (centered at AI_SCORE_DEFAULT = 100)
    // and populate gAiThinkingStruct->score[] + gAiBattleData->finalScore[][][] for
    // the stock AI test runner.
    for (slot = 0; slot < MAX_MON_MOVES; slot++)
        slotBestRaw[slot] = -0x7FFFFFFF;

    for (u32 i = 0; i < sSearch.nMy; i++)
    {
        if (sSearch.myActions[i].kind == 0)
        {
            u8 s = sSearch.myActions[i].slot;
            if (s < MAX_MON_MOVES && sSearch.actionScore[i] > slotBestRaw[s])
                slotBestRaw[s] = sSearch.actionScore[i];
        }
    }
    for (slot = 0; slot < MAX_MON_MOVES; slot++)
    {
        if (slotBestRaw[slot] > maxRaw)
            maxRaw = slotBestRaw[slot];
    }

    for (slot = 0; slot < MAX_MON_MOVES; slot++)
    {
        if (gBattleMons[battler].moves[slot] == MOVE_NONE
         || (gAiLogicData->moveLimitations[battler] & (1u << slot))
         || gBattleMons[battler].pp[slot] == 0
         || slotBestRaw[slot] == -0x7FFFFFFF)
        {
            SET_SCORE(battler, slot, 0);
        }
        else
        {
            // Rank-preserving mapping. The previous `diff / 2` band collapsed
            // distinct raw scores onto the same engine score (109), so moves
            // that the search had genuinely ordered came out tied and were then
            // resolved by the tie-break RNG. Rank spacing keeps every ordering
            // the search produced while staying inside the engine's score range.
            s32 sc;
            u32 rank = 0;
            u32 k;
            for (k = 0; k < MAX_MON_MOVES; k++)
            {
                if (slotBestRaw[k] != -0x7FFFFFFF && slotBestRaw[k] > slotBestRaw[slot])
                    rank++;
            }
            sc = AI_SCORE_DEFAULT + 10 - (s32)(rank * 4);
            if (slotBestRaw[slot] < -50 && maxRaw >= -20)
                sc = min(sc, AI_SCORE_DEFAULT - 10);
            if (sc < 1)
                sc = 1;
            SET_SCORE(battler, slot, sc);
        }

        for (def = 0; def < MAX_BATTLERS_COUNT; def++)
            gAiBattleData->finalScore[battler][def][slot] = gAiThinkingStruct->score[slot];
    }

    // Handle exact move-score ties via engine tie-break RNG so TIE_BREAK_SCORE tests work
    {
        u8 tiedSlots[MAX_MON_MOVES];
        u32 numTied = 0;

        for (slot = 0; slot < MAX_MON_MOVES; slot++)
        {
            if (gBattleMons[battler].moves[slot] == MOVE_NONE
             || (gAiLogicData->moveLimitations[battler] & (1u << slot))
             || gBattleMons[battler].pp[slot] == 0
             || slotBestRaw[slot] == -0x7FFFFFFF)
                continue;
            if (slotBestRaw[slot] == maxRaw)
                tiedSlots[numTied++] = (u8)slot;
        }
        #if TESTING
        if (gBattleTestRunnerState != NULL)
        {
            gBattleTestRunnerState->data.trial.scoreTieCount = max(1u, numTied);
            gBattleTestRunnerState->data.trial.targetTieCount = 1;
        }
        #endif
        if (numTied > 0)
        {
            if (numTied > 1 && !shouldSw)
            {
                enum RandomTag tieTag = IsDoubleBattle() ? RNG_AI_SCORE_TIE_DOUBLES_MOVE : RNG_AI_SCORE_TIE_SINGLES;
                chosenSlot = tiedSlots[RandomUniform(tieTag, 0, numTied - 1)];
            }
            else
            {
                chosenSlot = tiedSlots[0];
            }
        }
    }
    if (shouldSw && swMon < PARTY_SIZE)
    {
        gAiLogicData->shouldSwitch |= (1u << battler);
        gAiLogicData->mostSuitableMonId[battler] = swMon;
        gBattleStruct->AI_monToSwitchIntoId[battler] = swMon;
    }
    else
    {
        gAiLogicData->shouldSwitch &= ~(1u << battler);
        gBattleStruct->AI_monToSwitchIntoId[battler] = PARTY_SIZE;
    }

    gAiBattleData->chosenMoveIndex[battler] = (u8)chosenSlot;
    gAiBattleData->chosenTarget[battler] = target;
}

u32 AiDistill_ChooseMoveIndex(enum BattlerId battler)
{
    AiDistill_DecideTurn(battler);
#if TESTING
    TestRunner_Battle_CheckAiMoveScores(battler);
#endif
    return gAiBattleData->chosenMoveIndex[battler];
}

bool32 AiDistill_ShouldSwitch(enum BattlerId battler)
{
    return (gAiLogicData->shouldSwitch & (1u << battler)) != 0;
}

s32 AiDistill_MostSuitableMonToSwitchInto(enum BattlerId battler, u32 switchType)
{
    struct Pokemon *party = GetBattlerParty(battler);
    s32 lastId = GetAILastPartyIndex(battler);
    enum BattlerId in1, in2;
    u32 i;
    u32 nonAceCount = 0;
    s32 bestSlot = PARTY_SIZE;
    s32 bestScore = -0x7FFFFFFF;

    if (gBattleStruct->monToSwitchIntoId[battler] != PARTY_SIZE)
        return gBattleStruct->monToSwitchIntoId[battler];
    if (gBattleTypeFlags & BATTLE_TYPE_ARENA)
        return gBattlerPartyIndexes[battler] + 1;

    GetActiveBattlerIds(battler, &in1, &in2);

    if (gAiThinkingStruct->aiFlags[battler] & AI_FLAG_SEQUENCE_SWITCHING)
    {
        for (i = 0; i < (u32)lastId; i++)
        {
            if (!IsValidForBattle(&party[i]))
                continue;
            if (IsPartyMonOnFieldOrChosenToSwitch(battler, i, in1, in2))
                continue;
            if (IsPartyMonPlannedToBeSwitchedInByPartner(i, battler))
                continue;
            return (s32)i;
        }
        return PARTY_SIZE;
    }

    // Evaluate bench candidates with student's coverage & matchup model
    sSearch.battler = battler;
    sSearch.primaryFoe = GetOppositeBattler(battler);
    if (!IsBattlerAlive(sSearch.primaryFoe))
    {
        for (i = 0; i < gBattlersCount; i++)
        {
            if (i != battler && !IsBattlerAlly(i, battler) && IsBattlerAlive(i))
            {
                sSearch.primaryFoe = (u8)i;
                break;
            }
        }
    }
    sSearch.flags = gAiThinkingStruct->aiFlags[battler];
    NdLoadRuleset(&sSearch.rules);
    AiDistill_BuildObservation(&sSearch.obs, battler);
    NdBuildBeliefParticle(&sSearch.particles[0], sSearch.primaryFoe, battler, 0);

    for (i = 0; i < (u32)lastId && i < AI_DISTILL_PARTY_SIZE; i++)
    {
        if (i == gBattlerPartyIndexes[battler] && IsBattlerAlive(battler))
            continue;
        if (!IsValidForBattle(&party[i]))
            continue;
        if (IsPartyMonOnFieldOrChosenToSwitch(battler, i, in1, in2))
            continue;
        if (IsPartyMonPlannedToBeSwitchedInByPartner(i, battler))
            continue;
        if (!IsAceMon(battler, i))
            nonAceCount++;
    }

    for (i = 0; i < (u32)lastId && i < AI_DISTILL_PARTY_SIZE; i++)
    {
        s32 sc;
        if (i == gBattlerPartyIndexes[battler] && IsBattlerAlive(battler))
            continue;
        if (!IsValidForBattle(&party[i]))
            continue;
        if (IsPartyMonOnFieldOrChosenToSwitch(battler, i, in1, in2))
            continue;
        if (IsPartyMonPlannedToBeSwitchedInByPartner(i, battler))
            continue;
        if (nonAceCount > 0 && IsAceMon(battler, i))
            continue;

        NdEvalBenchCandidate((u8)i);
        sc = sSearch.bench[i].matchupScore;
        // Post-KO switch is free (does not absorb an attack on entry!)
        if (switchType == SWITCH_AFTER_KO)
        {
            sc += (sSearch.bench[i].hkoOut <= 1 && sSearch.bench[i].fasterThanFoe) ? 65 : 0;
            sc += (s32)GetMonData(&party[i], MON_DATA_LEVEL);
        }
        if (sc > bestScore)
        {
            bestScore = sc;
            bestSlot = (s32)i;
        }
    }

    // The bench evaluation above rebuilt sSearch.obs, the ruleset and particle 0
    // for this call, but left sSearch.myActions from whatever search ran before.
    // Mark the search stale so nothing scores those actions against this
    // observation (the pair must come from the same SearchBegin).
    sSearch.initialized = 0;

    if (switchType == SWITCH_MID_BATTLE_OPTIONAL && bestScore < -40)
        return PARTY_SIZE;

    return bestSlot;
}

bool32 AiDistill_ShouldUseItem(enum BattlerId battler)
{
    (void)battler;
    return FALSE;
}
