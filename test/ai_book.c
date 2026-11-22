#include "global.h"
#include "battle_ai_book.h"
#include "constants/items.h"
#include "constants/moves.h"
#include "constants/opponents.h"
#include "constants/species.h"
#include "test/test.h"

#if AI_DISTILL_BOOK

// In TESTING builds src/data.c omits gTrainers[], so we instantiate exact copies
// of representative trainers from src/data/trainers.party (or trainers_frlg.party)
// to prove Python<->GBA canonical partyHash parity, full-plan & cheap-plan
// decoding, doubles flags, off-switch fallback, and runtime staleness rejection.

#if IS_FRLG

static const struct TrainerMon sTestBrockParty[] = {
    { .species = SPECIES_GEODUDE, .lvl = 12, .moves = { MOVE_TACKLE, MOVE_DEFENSE_CURL } },
    { .species = SPECIES_ONIX,    .lvl = 14, .moves = { MOVE_TACKLE, MOVE_BIND, MOVE_ROCK_TOMB } },
};
static const struct Trainer sTestPrimaryBoss = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestBrockParty),
    .party = sTestBrockParty,
};

static const struct TrainerMon sTestMistyParty[] = {
    { .species = SPECIES_STARYU,  .lvl = 18, .moves = { MOVE_TACKLE, MOVE_HARDEN, MOVE_RECOVER, MOVE_WATER_PULSE } },
    { .species = SPECIES_STARMIE, .lvl = 21, .moves = { MOVE_SWIFT, MOVE_RECOVER, MOVE_RAPID_SPIN, MOVE_WATER_PULSE } },
};
static const struct Trainer sTestSecondaryBoss = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestMistyParty),
    .party = sTestMistyParty,
};

static const struct TrainerMon sTestYoungsterBenParty[] = {
    { .species = SPECIES_RATTATA, .lvl = 11 },
    { .species = SPECIES_EKANS,   .lvl = 11 },
};
static const struct Trainer sTestRouteTrainer = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestYoungsterBenParty),
    .party = sTestYoungsterBenParty,
};

#define T_PRIMARY_BOSS_ID   TRAINER_LEADER_BROCK
#define T_SECONDARY_BOSS_ID TRAINER_LEADER_MISTY
#define T_ROUTE_TRAINER_ID  TRAINER_YOUNGSTER_BEN

#else // !IS_FRLG (Emerald)

static const struct TrainerMon sTestArchieParty[] = {
    { .species = SPECIES_MIGHTYENA, .lvl = 41 },
    { .species = SPECIES_CROBAT,    .lvl = 41 },
    { .species = SPECIES_SHARPEDO,  .lvl = 43 },
};
static const struct Trainer sTestSecondaryBoss = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestArchieParty),
    .party = sTestArchieParty,
};

static const struct TrainerMon sTestNormanParty[] = {
    { .species = SPECIES_SPINDA,   .lvl = 27, .moves = { MOVE_TEETER_DANCE, MOVE_PSYBEAM, MOVE_FACADE, MOVE_ENCORE } },
    { .species = SPECIES_VIGOROTH, .lvl = 27, .moves = { MOVE_SLASH, MOVE_FACADE, MOVE_ENCORE, MOVE_FEINT_ATTACK } },
    { .species = SPECIES_LINOONE,  .lvl = 29, .moves = { MOVE_SLASH, MOVE_BELLY_DRUM, MOVE_FACADE, MOVE_HEADBUTT } },
    { .species = SPECIES_SLAKING,  .lvl = 31, .heldItem = ITEM_SITRUS_BERRY, .moves = { MOVE_COUNTER, MOVE_YAWN, MOVE_FACADE, MOVE_FAINT_ATTACK } },
};
static const struct Trainer sTestPrimaryBoss = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestNormanParty),
    .party = sTestNormanParty,
};

static const struct TrainerMon sTestNormanCounterParty[] = {
    { .species = SPECIES_VIGOROTH, .lvl = 28, .moves = { MOVE_ENCORE, MOVE_YAWN, MOVE_SLASH, MOVE_FACADE } },
    { .species = SPECIES_ZANGOOSE, .lvl = 29, .moves = { MOVE_TAUNT, MOVE_ROAR, MOVE_CRUSH_CLAW, MOVE_QUICK_ATTACK } },
    { .species = SPECIES_SLAKING,  .lvl = 31, .heldItem = ITEM_SITRUS_BERRY, .moves = { MOVE_COUNTER, MOVE_YAWN, MOVE_FACADE, MOVE_FEINT_ATTACK } },
};
static const struct Trainer sTestNormanCounter = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestNormanCounterParty),
    .party = sTestNormanCounterParty,
};

static const struct TrainerMon sTestSawyerParty[] = {
    { .species = SPECIES_GEODUDE, .lvl = 21 },
};
static const struct Trainer sTestRouteTrainer = {
    .battleType = TRAINER_BATTLE_TYPE_SINGLES,
    .partySize = ARRAY_COUNT(sTestSawyerParty),
    .party = sTestSawyerParty,
};

#define T_PRIMARY_BOSS_ID   TRAINER_NORMAN_1
#define T_SECONDARY_BOSS_ID TRAINER_ARCHIE
#define T_ROUTE_TRAINER_ID  TRAINER_SAWYER_1

#endif // IS_FRLG

TEST("Book: trainer id index is strictly sorted for O(log N) binary search")
{
    u32 count = AiBook_TrainerCount();
    u16 prev = 0;

    EXPECT_GT(count, 0u);
    for (u32 i = 0; i < count; i++)
    {
        u16 tid = AiBook_TrainerIdAt(i);

        if (i > 0)
            EXPECT_GT(tid, prev);
        prev = tid;
        EXPECT_EQ(AiBook_FindIndex(tid), (s32)i);
    }
}

TEST("Book: Python and GBA partyHash agree on bosses and chain counter trainers")
{
    s32 idx;

    idx = AiBook_FindIndex(T_PRIMARY_BOSS_ID);
    EXPECT_GE(idx, 0);
    EXPECT_EQ(AiBook_HashTrainer(&sTestPrimaryBoss), AiBook_RecordPartyHashAt((u32)idx));

    idx = AiBook_FindIndex(T_SECONDARY_BOSS_ID);
    EXPECT_GE(idx, 0);
    EXPECT_EQ(AiBook_HashTrainer(&sTestSecondaryBoss), AiBook_RecordPartyHashAt((u32)idx));

#if !IS_FRLG
    idx = AiBook_FindIndex(TRAINER_NORMAN_COUNTER);
    EXPECT_GE(idx, 0);
    EXPECT_EQ(AiBook_HashTrainer(&sTestNormanCounter), AiBook_RecordPartyHashAt((u32)idx));
#endif
}

TEST("Book: missing trainers and TRAINER_NONE fall back to search")
{
    struct AiBookHandPlan plan;

    EXPECT_EQ(AiBook_FindIndex(TRAINER_NONE), -1);
    EXPECT(!AiBook_LookupHandPlan(TRAINER_NONE, &sTestPrimaryBoss, &plan));
    EXPECT_EQ(AiBook_FindIndex(0xFFFE), -1);
    EXPECT(!AiBook_LookupHandPlan(0xFFFE, &sTestPrimaryBoss, &plan));

    // In --scope bosses builds, route trainers are absent and fall back cleanly.
    // In --scope all builds, route trainers resolve to the cheap plan tier.
    if (AiBook_FindIndex(T_ROUTE_TRAINER_ID) < 0)
    {
        EXPECT(!AiBook_LookupHandPlan(T_ROUTE_TRAINER_ID, &sTestRouteTrainer, &plan));
    }
    else
    {
        u16 leads[AI_BOOK_EXACT_LEADS];

        EXPECT(AiBook_LookupHandPlan(T_ROUTE_TRAINER_ID, &sTestRouteTrainer, &plan));
        EXPECT_EQ(plan.isFull, 0u);
        EXPECT_EQ(plan.partySize, sTestRouteTrainer.partySize);
        EXPECT(!AiBook_GetLeadTable(T_ROUTE_TRAINER_ID, &sTestRouteTrainer, leads));
    }
}

TEST("Book: mutating a trainer party drops only that record via partyHash")
{
    struct Trainer mutated = sTestPrimaryBoss;
    struct TrainerMon mutatedParty[PARTY_SIZE];
    struct AiBookHandPlan plan;

    EXPECT(AiBook_LookupHandPlan(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, &plan));
    EXPECT_EQ(plan.isFull, 1u);
    EXPECT_EQ(plan.partySize, sTestPrimaryBoss.partySize);

    memcpy(mutatedParty, sTestPrimaryBoss.party, sizeof(struct TrainerMon) * sTestPrimaryBoss.partySize);
    mutatedParty[0].lvl += 1;
    mutated.party = mutatedParty;

    // Mutated boss must miss (falls back to search), while the other boss still hits.
    EXPECT(!AiBook_LookupHandPlan(T_PRIMARY_BOSS_ID, &mutated, &plan));
    EXPECT(AiBook_LookupHandPlan(T_SECONDARY_BOSS_ID, &sTestSecondaryBoss, &plan));
}

TEST("Book: per-trainer off switch forces fallback to search")
{
    struct AiBookHandPlan plan;

    AiBook_TestSetForceOff(T_PRIMARY_BOSS_ID);
    EXPECT(!AiBook_LookupHandPlan(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, &plan));
    AiBook_TestSetForceOff(0);
    EXPECT(AiBook_LookupHandPlan(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, &plan));
}

TEST("Book: boss full plan has ace, sacrifice order, orientations, threats, and exact leads")
{
    struct AiBookHandPlan plan;
    u16 leads[AI_BOOK_EXACT_LEADS];
    bool32 anyThreat = FALSE;
    bool32 anySac = FALSE;

    EXPECT(AiBook_LookupHandPlan(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, &plan));
    EXPECT_EQ(plan.isFull, 1u);
    EXPECT_EQ(plan.partySize, sTestPrimaryBoss.partySize);
#if IS_FRLG
    // Brock's Onix (slot 1, Lv 14) is his ace.
    EXPECT_EQ(plan.aceSlot, 1u);
    EXPECT_EQ(plan.mons[1].isAce, 1u);
    EXPECT_EQ(plan.mons[1].commitRank, 1u);
    // Misty's Starmie has Recover -> ANCHOR primary or secondary.
    {
        struct AiBookHandPlan mistyPlan;
        EXPECT(AiBook_LookupHandPlan(TRAINER_LEADER_MISTY, &sTestSecondaryBoss, &mistyPlan));
        EXPECT_EQ(mistyPlan.aceSlot, 1u);
        EXPECT(mistyPlan.mons[1].orientPrimary == AI_INTEL_ORIENT_ANCHOR
            || mistyPlan.mons[1].orientSecondary == AI_INTEL_ORIENT_ANCHOR);
    }
#else
    // Norman's Slaking (slot 3, Lv 31 @ Sitrus Berry) is his ace.
    EXPECT_EQ(plan.aceSlot, 3u);
    EXPECT_EQ(plan.mons[3].isAce, 1u);
    EXPECT_EQ(plan.mons[3].commitRank, 3u);
    // Linoone (Belly Drum) should classify with SETUP primary or secondary.
    EXPECT(plan.mons[2].orientPrimary == AI_INTEL_ORIENT_SETUP
        || plan.mons[2].orientSecondary == AI_INTEL_ORIENT_SETUP);
    // Tate & Liza are a doubles boss.
    {
        s32 idx = AiBook_FindIndex(TRAINER_TATE_AND_LIZA_1);
        EXPECT_GE(idx, 0);
        EXPECT(AiBook_RecordFlagsAt((u32)idx) & AI_BOOK_FLAG_DOUBLES);
    }
#endif

    for (u32 i = 0; i < plan.partySize; i++)
    {
        if (plan.mons[i].threatMask != 0)
            anyThreat = TRUE;
        if (plan.mons[i].isSacrifice)
            anySac = TRUE;
    }
    EXPECT(anyThreat);
    EXPECT(anySac);

    EXPECT(AiBook_GetLeadTable(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, leads));
    EXPECT_NE(leads[0], SPECIES_NONE);
}

TEST("Book: offline build claims zero verified entries and falls back on decision lookup")
{
    struct AiBookDecision dec;

    EXPECT_EQ(AiBook_VerifiedEntryCount(), 0u);
    EXPECT(!AiBook_LookupDecision(T_PRIMARY_BOSS_ID, &sTestPrimaryBoss, 0, &dec));
}

#endif // AI_DISTILL_BOOK
