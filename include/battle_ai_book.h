#ifndef GUARD_BATTLE_AI_BOOK_H
#define GUARD_BATTLE_AI_BOOK_H

#include "config/book.h"
#include "config/general.h"
#include "config/species_enabled.h"
#include "config/pokemon.h"
#include "config/battle.h"
#include "config/ai.h"
#include "constants/ai_intel.h"
#include "data.h"

// Scope ids emitted by tools/ai-distill/book/make_book.py.
// The table layout and O(log N) lookup are identical across all three scopes.
#define AI_BOOK_SCOPE_BOSSES 1u
#define AI_BOOK_SCOPE_ALL    2u
#define AI_BOOK_SCOPE_IDS    3u

// Trainer record flags (byte 7 of each 8-byte record in sAiBookTrainerRecords).
#define AI_BOOK_FLAG_OFF            (1u << 0) // per-trainer off switch (exclude.txt)
#define AI_BOOK_FLAG_DOUBLES        (1u << 1) // doubles trainer
#define AI_BOOK_FLAG_HAS_LEAD_TABLE (1u << 2) // 8 exact-lead species ids in sAiBookLeadTables
#define AI_BOOK_FLAG_FULL_PLAN      (1u << 3) // 1 = full plan tier, 0 = cheap plan tier
#define AI_BOOK_FLAG_VERIFIED       (1u << 4) // 1 = arena-verified decision entries present
#define AI_BOOK_FLAG_IN_CHAIN       (1u << 5) // member of an intel.txt crony chain

// Threat-class bitmask (4 bits per mon in full plan).
#define AI_BOOK_THREAT_FAST_PHYS     (1u << 0)
#define AI_BOOK_THREAT_FAST_SPEC     (1u << 1)
#define AI_BOOK_THREAT_BULKY_WALL    (1u << 2)
#define AI_BOOK_THREAT_SETUP_SWEEPER (1u << 3)

// Gimmick kind (3 bits) and timing (2 bits).
enum AiBookGimmickKind
{
    AI_BOOK_GIMMICK_NONE = 0,
    AI_BOOK_GIMMICK_MEGA = 1,
    AI_BOOK_GIMMICK_Z_MOVE = 2,
    AI_BOOK_GIMMICK_DYNAMAX = 3,
    AI_BOOK_GIMMICK_TERA = 4,
};

enum AiBookGimmickTiming
{
    AI_BOOK_GIMMICK_NEVER = 0,
    AI_BOOK_GIMMICK_ON_ENTRY = 1,
    AI_BOOK_GIMMICK_WHEN_THREATENED = 2,
    AI_BOOK_GIMMICK_ACE_FINISH = 3,
};

// Lead preference reason (3 bits, cheap plan).
enum AiBookLeadReason
{
    AI_BOOK_LEAD_SLOT0 = 0,
    AI_BOOK_LEAD_FASTEST_OFFENSE = 1,
    AI_BOOK_LEAD_TYPE_MATCHUP = 2,
    AI_BOOK_LEAD_SETUP = 3,
    AI_BOOK_LEAD_PIVOT = 4,
    AI_BOOK_LEAD_ANCHOR = 5,
};

#define AI_BOOK_EXACT_LEADS   8u
#define AI_BOOK_RECORD_STRIDE 8u
#define AI_BOOK_ORIENT_NONE   7u

// Build-time config fingerprint. Must stay in sync with parse_configs() in
// tools/ai-distill/book/make_book.py; a mismatch fails _Static_assert at build time.
#define AI_BOOK_GIMMICK_MASK \
    (((u32)(P_MEGA_EVOLUTIONS != 0) << 0) \
   | ((u32)(P_PRIMAL_REVERSIONS != 0) << 1) \
   | ((u32)(P_ULTRA_BURST_FORMS != 0) << 2) \
   | ((u32)(P_GIGANTAMAX_FORMS != 0) << 3) \
   | ((u32)(P_TERA_FORMS != 0) << 4) \
   | ((u32)(B_TERA_ORB_ALWAYS_CHARGED != 0) << 5) \
   | ((u32)(B_FLAG_DYNAMAX_BATTLE != 0) << 6) \
   | ((u32)(B_FLAG_TERA_ORB_CHARGED != 0) << 7))

#define AI_BOOK_SPECIES_GEN_MASK \
    (((u32)(P_GEN_1_POKEMON != 0) << 0) \
   | ((u32)(P_GEN_2_POKEMON != 0) << 1) \
   | ((u32)(P_GEN_3_POKEMON != 0) << 2) \
   | ((u32)(P_GEN_4_POKEMON != 0) << 3) \
   | ((u32)(P_GEN_5_POKEMON != 0) << 4) \
   | ((u32)(P_GEN_6_POKEMON != 0) << 5) \
   | ((u32)(P_GEN_7_POKEMON != 0) << 6) \
   | ((u32)(P_GEN_8_POKEMON != 0) << 7) \
   | ((u32)(P_GEN_9_POKEMON != 0) << 8) \
   | ((u32)(P_REGIONAL_FORMS != 0) << 9))

#define AI_BOOK_GEN_TAG_CORE \
    ((((u32)(AI_BOOK_GIMMICK_MASK) & 0xFFu) << 24) \
   | (((u32)(AI_BOOK_SPECIES_GEN_MASK) & 0x3FFu) << 14) \
   | (((u32)(P_LVL_UP_LEARNSETS) & 0xFu) << 10) \
   | (((u32)(B_UPDATED_TYPE_MATCHUPS) & 0xFu) << 6) \
   | (((u32)(B_PHYSICAL_SPECIAL_SPLIT) & 0xFu) << 2) \
   | (((u32)(P_UPDATED_TYPES >= GEN_6) & 0x1u) << 1) \
   | ((u32)(IS_FRLG != 0)))

#define AI_BOOK_EXPECTED_GEN_TAG \
    (AI_BOOK_GEN_TAG_CORE \
   ^ (((u32)(P_UPDATED_STATS) & 0xFu) * 0x04010041u) \
   ^ (((u32)(B_UPDATED_MOVE_DATA) & 0xFu) * 0x08020082u) \
   ^ (((u32)(B_UPDATED_MOVE_TYPES) & 0xFu) * 0x10040104u))

struct AiBookMonPlan
{
    u8 orientPrimary;   // AiIntelOrientation (0..4) or AI_BOOK_ORIENT_NONE (7)
    u8 orientSecondary; // AiIntelOrientation (0..4) or AI_BOOK_ORIENT_NONE (7)
    u8 orientShareQ;    // 0=<40%, 1=40-59%, 2=60-79%, 3=>=80%
    u8 threatMask;      // AI_BOOK_THREAT_*
    u8 commitRank;      // 0..partySize-1 (0 = earliest sacrifice, partySize-1 = ace)
    u8 isSacrifice;     // 1 = designated sacrifice/pivot fodder
    u8 isAce;           // 1 = designated ace
    u8 gimmickKind;     // AI_BOOK_GIMMICK_*
    u8 gimmickTiming;   // AI_BOOK_GIMMICK_*
};

struct AiBookHandPlan
{
    u8 isFull;          // 1 = full plan (mons[] populated), 0 = cheap plan
    u8 partySize;
    u8 pace;            // 0 = preserve, 1 = trade
    u8 aceSlot;         // valid when isFull == 1
    u8 leadPrefSlot;
    u8 leadPrefReason;  // AI_BOOK_LEAD_* (valid when isFull == 0)
    u8 firstSacSlot;    // valid when isFull == 1
    u8 flags;           // AI_BOOK_FLAG_*
    u8 teamOrientPrimary;
    u8 teamOrientSecondary;
    u8 teamOrientShareQ;
    u8 teamGimmickKind;
    u8 teamGimmickTiming;
    struct AiBookMonPlan mons[PARTY_SIZE];
};

// Placeholder decoded decision entry for future arena-verified lines.
struct AiBookDecision
{
    u8 kind[3];
    u8 slot[3];
    u8 target[3];
    u8 weight[3];
    s8 value;
};

// Canonical FNV-1a-16 party + config fingerprint (matches make_book.py).
u16 AiBook_HashTrainer(const struct Trainer *trainer);

// O(log N) binary search over sAiBookTrainerIds[]. Returns -1 if absent.
s32 AiBook_FindIndex(u16 trainerId);

// All lookups return FALSE (fall back to ordinary search) on missing trainer,
// AI_BOOK_FLAG_OFF, partyHash mismatch, or AI_DISTILL_BOOK == 0.
bool32 AiBook_LookupHandPlan(u16 trainerId, const struct Trainer *trainer, struct AiBookHandPlan *out);
bool32 AiBook_GetLeadTable(u16 trainerId, const struct Trainer *trainer, u16 outSpecies[AI_BOOK_EXACT_LEADS]);
bool32 AiBook_LookupDecision(u16 trainerId, const struct Trainer *trainer, u16 localKey, struct AiBookDecision *out);

// Table inspection helpers (used by tests and diagnostics).
u32 AiBook_TrainerCount(void);
u32 AiBook_VerifiedEntryCount(void);
u16 AiBook_TrainerIdAt(u32 index);
u16 AiBook_RecordPartyHashAt(u32 index);
u8 AiBook_RecordFlagsAt(u32 index);

#if TESTING && AI_DISTILL_BOOK
void AiBook_TestSetForceOff(u16 trainerId); // 0 clears
#endif

#endif // GUARD_BATTLE_AI_BOOK_H
