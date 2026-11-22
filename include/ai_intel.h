#ifndef GUARD_AI_INTEL_H
#define GUARD_AI_INTEL_H

#include "constants/ai_intel.h"

// One player Pokemon as a crony reported it. Only observed facts are stored:
// the species and level it was sent out at, the moves it actually used, the
// ability and hold effect that revealed themselves, and two coarse tells.
struct AiIntelMon
{
    u16 species;
    u16 moves[MAX_MON_MOVES];
    u16 ability;
    u8 level;
    u8 itemEffect;
    u8 flags;      // AI_INTEL_MON_*
    u8 reserved;
};

// One (situation, action) cell of the player's habit table.
struct PACKED AiIntelHabit
{
    u8 key;
    u8 count;
};

// What a chain knows about the player. One record per chain.
struct AiIntelGroup
{
    u16 magic;
    u8 group;
    u8 seen;         // mons reported
    u8 confidence;   // 0..255, decayed by battles spent elsewhere
    u8 flags;        // AI_INTEL_GROUP_*
    u8 version;
    u8 checksum;
    struct AiIntelMon mons[PARTY_SIZE];
    u16 switches;    // the player's switches in the reporting battle(s)
    u8 heals;
    u8 revives;
    u8 turns;
    u8 led;          // party index of the mon that led
    u8 orderMask;    // which party slots were sent out
    u8 decay;        // battles since the last report
    u16 lastMapGroup;
    u16 lastMapNum;
    u16 reportedAtBattle; // save->battles when this record was written
    u16 reserved;
    struct AiIntelHabit habits[AI_INTEL_HABIT_SLOTS];
};

struct AiIntelSave
{
    u16 magic;
    u8 active;       // index into groups of the chain being filled
    u8 used;         // group records written so far (saturating)
    u8 version;
    u8 reserved;
    u16 battles;     // trainer battles seen since the record was created
    struct AiIntelGroup groups[AI_INTEL_SAVED_GROUPS];
};
_Static_assert(sizeof(struct AiIntelMon) == 16, "struct AiIntelMon size changed");
_Static_assert(sizeof(struct AiIntelHabit) == 2, "struct AiIntelHabit size changed");
_Static_assert(sizeof(struct AiIntelGroup) == 136, "struct AiIntelGroup size changed");
_Static_assert(sizeof(struct AiIntelSave) == (8 + AI_INTEL_SAVED_GROUPS * 136), "struct AiIntelSave size changed");

// --- battle lifecycle (called by the engine hooks) -------------------------

void AiIntel_BattleBegin(void);   // resolve group/role, reset the observation buffer
void AiIntel_BattleEnd(void);     // commit observations to the save record

void AiIntel_ObserveSendOut(u32 battler);
void AiIntel_ObserveMove(u32 battler, u16 move);
void AiIntel_ObserveAbility(u32 battler, u16 ability);
void AiIntel_ObserveItemEffect(u32 battler, u8 holdEffect);
void AiIntel_ObserveLeave(u32 battler);

// Let the AI use the record: seed the belief for one battler (the boss reads
// intel about the player), and answer "was this move reported?".
void AiIntel_ApplyToBattler(u32 battler);
bool32 AiIntel_KnowsMove(u32 battler, u16 move);

// --- record access ---------------------------------------------------------

struct AiIntelSave *AiIntel_GetSave(void);
u8 AiIntel_TrainerRole(u16 trainerId);      // AI_INTEL_ROLE_*
u8 AiIntel_TrainerGroup(u16 trainerId);     // 0 = not in a chain
u8 AiIntel_Confidence(void);                // active chain, decayed 0..255
void AiIntel_ResetChain(void);              // script: the chain is broken
void AiIntel_LockChain(void);               // script: no further reports

// --- orientation classifier ------------------------------------------------

// Deterministic, table-driven. out[] is a soft mixture summing to 255 (all
// zero when nothing about the set has been observed).
void AiIntel_ClassifyMon(const struct AiIntelMon *mon, u16 referenceLevel,
                         u8 out[AI_INTEL_ORIENT_COUNT]);

// --- script queries (docs/tutorials/ai_intel.md) ---------------------------

u8 AiIntel_HabitCount(u8 situation, u8 action); // habit table cell, 0 if unseen
u8 AiIntel_SeenCount(void);
u8 AiIntel_CountSeenOfType(u8 type);
u8 AiIntel_OrientWeightOfBest(u8 orient);
u16 AiIntel_HighestLevelSeen(void);
bool32 AiIntel_HasSeenSpecies(u16 species);
bool32 AiIntel_HasSeenMove(u16 move);

#if AI_DISTILL_INTEL_TEXT
bool32 AiIntel_BufferIntroText(void);
#endif

// --- test seams (TESTING builds only) --------------------------------------
#if TESTING && AI_DISTILL_INTEL
void AiIntel_TestReset(void);
void AiIntel_TestSetRecord(u8 group, const struct AiIntelGroup *rec);
void AiIntel_TestSetActive(u8 group, u8 role);
void AiIntel_TestSetGroup(u8 group, u8 role); // forces the next battle's chain
void AiIntel_TestSetReporting(bool32 enabled); // FALSE: crony reports are not written (control arm)
#endif

#endif // GUARD_AI_INTEL_H
