#ifndef GUARD_BATTLE_AI_DISTILL_H
#define GUARD_BATTLE_AI_DISTILL_H

// Pokefish, the distilled battle AI ("the student").
//
// The student replaces the per-move score accumulation with a small integer
// value model (src/data/ai_distill_model.h) and a resumable anytime search over
// sampled beliefs about the opponent. It is compiled in with AI_DISTILL_STUDENT
// and enabled per trainer with AI_FLAG_DISTILL_STUDENT.
//
// Nothing here is allowed to know about specific moves, abilities or items beyond
// what the engine's own tables (gMovesInfo, gAbilitiesInfo, gItemsInfo) say, so a
// tree with new content retrains instead of breaking.

#include "config/battle.h"

#define AI_DISTILL_MAX_BATTLERS 4
#define AI_DISTILL_PARTY_SIZE   6

// ---------------------------------------------------------------------------
// Observation
// ---------------------------------------------------------------------------

// Everything the student may legally know about one Pokemon. Fields in
// `believed*` are only filled from the student's belief model; they are never
// read straight out of the battle state for an opposing Pokemon unless the
// active flag set grants omniscience.
struct AiDistillMonObs
{
    u16 species;
    u16 level;
    u16 hp;
    u16 maxHp;
    u16 stats[5];      // attack, defense, speed, spatk, spdef (effective, no stages)
    s8  boosts[5];     // attack, defense, speed, spatk, spdef
    u16 types[3];
    u8  typeCount;
    u16 status1;
    u8  onField;
    u8  partyIndex;
    u8  partyAlive;
    u16 partyHp[AI_DISTILL_PARTY_SIZE];
    u16 partyMaxHp[AI_DISTILL_PARTY_SIZE];
    u16 partySpecies[AI_DISTILL_PARTY_SIZE];

    // Revealed or believed below.
    u16 moveIds[MAX_MON_MOVES];  // MOVE_NONE for slots never revealed/known
    u8  moveKnownMask;           // bit per slot: 1 = actually known, 0 = believed
    u16 item;
    u16 ability;
    u8  itemKnown;
    u8  abilityKnown;

    // Volatile summary, one byte per class (0/1 or a small counter).
    u8  volConfused;
    u8  volFlinch;
    u8  volSubstitute;
    u8  volLeechSeed;
    u8  volTrapped;
    u8  volTaunt;
    u8  volEncore;
    u8  volProtectUses;
    u8  volYawn;
    u8  volPerishTimer;
    u8  volCursed;
    u8  volSaltCure;
    u8  volSemiInvulnerable;
    u8  volFocusEnergy;
    u8  volAquaRing;
    u8  volBide;
    u8  volDestinyBond;
    u8  volDisabledMoveSlot;
    u8  volEncoreMoveSlot;
    u16 volDisableTimer;
    u16 volEncoreTimer;
};

// The engine's own per-move simulation for one attacker against one target,
// computed against the observed (not the true) opponent state.
struct AiDistillMoveObs
{
    u16 move;
    u8  targetCount;
    u8  targets[2];          // battler ids
    u16 dmgMin[2];
    u16 dmgMedian[2];
    u16 dmgMax[2];
    u16 effectiveness[2];    // Q_4_12
    u8  accuracy[2];
    u8  usable;              // 0 if limited by choice/taunt/etc
    u16 priority;
    u8  category;            // damage category
    u16 effect;              // enum BattleMoveEffects
    u8  isStatus;
};

struct AiDistillObs
{
    u16 turn;
    u8  battlersCount;
    u8  battler;
    u8  presence;            // bitmask of live battlers
    u8  doubles;
    u8  weather;
    u8  terrain;
    u8  speedOrder[AI_DISTILL_MAX_BATTLERS];
    u8  moveLimitations;
    u8  usableGimmick;
    u8  reserve[2];
    u32 sideStatus[2];       // gSideStatuses
    struct AiDistillMonObs mons[AI_DISTILL_MAX_BATTLERS];
    struct AiDistillMoveObs moves[MAX_MON_MOVES];
};

struct AiDistillSearchStats
{
    u32 slicesRun;
    u32 virtualCycles;
    u32 hwCycles;
    u32 lastSliceHwCycles;
    u32 leakChecks;
    u32 leakFailures;
    u8  particlesDone;
    u8  depthRolloutsDone;
    u8  regretItersDone;
    u8  done;
};

void AiDistill_BuildObservation(struct AiDistillObs *obs, enum BattlerId battler);

// Clean reveal tracking (uncontaminated by Ai_InitPartyStruct opponent omniscience).
void AiDistill_ResetReveals(void);
void AiDistill_NoteRevealSwitchIn(enum BattlerId battler);
void AiDistill_NoteRevealMove(enum BattlerId battler, u16 move);
void AiDistill_NoteRevealAbility(enum BattlerId battler, u16 ability);
void AiDistill_NoteRevealItem(enum BattlerId battler, u16 item, u16 holdEffect);
u16  AiDistill_EstimateCanonicalStat(u16 species, u8 level, u8 statIndex, u8 spreadKind);

bool32 AiDistill_IsStudentBattler(enum BattlerId battler);

// Resumable anytime search task and student decision entry points.
void AiDistill_SearchBegin(enum BattlerId battler, u64 flags);
bool32 AiDistill_SearchTick(u32 cycleBudget);
u32  AiDistill_SearchBest(enum BattlerId battler, bool32 *outShouldSwitch, u8 *outSwitchMonId, u8 *outTarget);
void AiDistill_GetSearchStats(struct AiDistillSearchStats *outStats);
bool32 AiDistill_RunLeakCheck(enum BattlerId battler, u32 numTrials);

void AiDistill_DecideTurn(enum BattlerId battler);
u32  AiDistill_ChooseMoveIndex(enum BattlerId battler);
bool32 AiDistill_ShouldSwitch(enum BattlerId battler);
s32  AiDistill_MostSuitableMonToSwitchInto(enum BattlerId battler, u32 switchType);
bool32 AiDistill_ShouldUseItem(enum BattlerId battler);

#endif // GUARD_BATTLE_AI_DISTILL_H
