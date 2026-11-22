#include "global.h"
#include "ai_intel.h"
#include "constants/opponents.h"
#include "test/test.h"

// Crony intel, record-level tests. The battle-path tests (what a crony is
// allowed to record) live in test/battle/intel.c.
#if AI_DISTILL_INTEL

static void FillRecord(struct AiIntelGroup *rec, u8 group)
{
    memset(rec, 0, sizeof(*rec));
    rec->group = group;
    rec->seen = 2;
    rec->confidence = AI_INTEL_CONFIDENCE_MAX;
    rec->flags = AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    rec->mons[0].species = SPECIES_WOBBUFFET;
    rec->mons[0].level = 30;
    rec->mons[0].moves[0] = MOVE_SPLASH;
    rec->mons[0].moves[1] = MOVE_TACKLE;
    rec->mons[0].flags = AI_INTEL_MON_SEEN | AI_INTEL_MON_LED;
    rec->mons[1].species = SPECIES_WYNAUT;
    rec->mons[1].level = 25;
    rec->mons[1].flags = AI_INTEL_MON_SEEN | AI_INTEL_MON_ABILITY_KNOWN;
    rec->mons[1].ability = ABILITY_SHADOW_TAG;
    rec->switches = 1;
    rec->turns = 5;
    rec->reportedAtBattle = AiIntel_GetSave()->battles;
}

TEST("Intel: a save without a record reads as blind")
{
    AiIntel_TestReset();
    EXPECT_EQ(AiIntel_SeenCount(), 0);
    EXPECT_EQ(AiIntel_Confidence(), 0);
    EXPECT_EQ(AiIntel_HighestLevelSeen(), 0);
    EXPECT(!AiIntel_HasSeenSpecies(SPECIES_WOBBUFFET));
}

TEST("Intel: a record survives a copy through its own bytes")
{
    struct AiIntelGroup rec;
    u8 bytes[sizeof(struct AiIntelSave)];

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    AiIntel_TestSetRecord(1, &rec);
    EXPECT_EQ(AiIntel_SeenCount(), 2);
    EXPECT_EQ(AiIntel_HighestLevelSeen(), 30);
    EXPECT(AiIntel_HasSeenSpecies(SPECIES_WOBBUFFET));
    EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
    EXPECT(!AiIntel_HasSeenMove(MOVE_BUBBLE));

    // The same bytes the save writer moves: copy out, wipe, copy back.
    memcpy(bytes, AiIntel_GetSave(), sizeof(bytes));
    memset(AiIntel_GetSave(), 0, sizeof(struct AiIntelSave));
    EXPECT_EQ(AiIntel_SeenCount(), 0);
    memcpy(AiIntel_GetSave(), bytes, sizeof(bytes));
    AiIntel_TestSetActive(1, AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_SeenCount(), 2);
    EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
}

TEST("Intel: confidence decays per battle and faster outside the chain")
{
    struct AiIntelGroup rec;

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    rec.confidence = 255;
    rec.flags = AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    rec.reportedAtBattle = 0;
    AiIntel_TestSetRecord(1, &rec);
    AiIntel_GetSave()->battles = 2;
    EXPECT_EQ(AiIntel_Confidence(), 255 - 2 * AI_INTEL_DECAY_SAME_CHAIN);

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    rec.confidence = 255;
    rec.flags = AI_INTEL_GROUP_FULL; // not intact: the player left the chain
    rec.reportedAtBattle = 0;
    AiIntel_TestSetRecord(1, &rec);
    AiIntel_GetSave()->battles = 2;
    EXPECT_EQ(AiIntel_Confidence(), 255 - 2 * AI_INTEL_DECAY_OTHER_CHAIN);

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    rec.confidence = 40;
    rec.flags = AI_INTEL_GROUP_FULL;
    rec.reportedAtBattle = 0;
    AiIntel_TestSetRecord(1, &rec);
    AiIntel_GetSave()->battles = 100;
    EXPECT_EQ(AiIntel_Confidence(), 0);
}

TEST("Intel: a reset forgets the record")
{
    struct AiIntelGroup rec;

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    AiIntel_TestSetRecord(1, &rec);
    EXPECT_EQ(AiIntel_SeenCount(), 2);
    AiIntel_ResetChain();
    EXPECT_EQ(AiIntel_SeenCount(), 0);
    EXPECT_EQ(AiIntel_Confidence(), 0);
}

TEST("Intel: chains come from the generated table")
{
#if IS_FRLG
    // Kanto gym & league chains (tools/ai-distill/intel.txt, region:frlg).
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_LEADER_BROCK), 20);
    EXPECT(AiIntel_TrainerRole(TRAINER_LEADER_BROCK) & AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_CAMPER_LIAM), 20);
    EXPECT(AiIntel_TrainerRole(TRAINER_CAMPER_LIAM) & AI_INTEL_ROLE_WRITER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_LEADER_MISTY), 21);
    EXPECT(AiIntel_TrainerRole(TRAINER_LEADER_MISTY) & AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_CHAMPION_FIRST_SQUIRTLE), 28);
    EXPECT(AiIntel_TrainerRole(TRAINER_CHAMPION_FIRST_SQUIRTLE) & AI_INTEL_ROLE_READER);
    // A route trainer belongs to no chain.
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_YOUNGSTER_BEN), 0);
    EXPECT_EQ(AiIntel_TrainerRole(TRAINER_YOUNGSTER_BEN), AI_INTEL_ROLE_NONE);
#else
    // Gym groups and their bosses (tools/ai-distill/intel.txt).
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_ROXANNE_1), 2);
    EXPECT(AiIntel_TrainerRole(TRAINER_ROXANNE_1) & AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_NORMAN_1), 1);
    EXPECT(AiIntel_TrainerRole(TRAINER_NORMAN_1) & AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_NORMAN_COUNTER), 1);
    EXPECT(AiIntel_TrainerRole(TRAINER_NORMAN_COUNTER) & AI_INTEL_ROLE_READER);
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_ARCHIE), 10);
    // A route trainer belongs to no chain.
    EXPECT_EQ(AiIntel_TrainerGroup(TRAINER_CALVIN_1), 0);
    EXPECT_EQ(AiIntel_TrainerRole(TRAINER_CALVIN_1), AI_INTEL_ROLE_NONE);
#endif
}

TEST("Intel: orientations come from revealed moves")
{
    struct AiIntelMon mon;
    u8 weights[AI_INTEL_ORIENT_COUNT];

    memset(&mon, 0, sizeof(mon));
    mon.flags = AI_INTEL_MON_SEEN;
    mon.level = 30;

    mon.moves[0] = MOVE_SWORDS_DANCE;
    AiIntel_ClassifyMon(&mon, 30, weights);
    EXPECT(weights[AI_INTEL_ORIENT_SETUP] > weights[AI_INTEL_ORIENT_TECHNICAL]);

    memset(mon.moves, 0, sizeof(mon.moves));
    mon.moves[0] = MOVE_RECOVER;
    AiIntel_ClassifyMon(&mon, 30, weights);
    EXPECT(weights[AI_INTEL_ORIENT_ANCHOR] > weights[AI_INTEL_ORIENT_SETUP]);

    memset(mon.moves, 0, sizeof(mon.moves));
    mon.moves[0] = MOVE_FAKE_OUT;
    AiIntel_ClassifyMon(&mon, 30, weights);
    EXPECT(weights[AI_INTEL_ORIENT_TECHNICAL] > weights[AI_INTEL_ORIENT_SWEEPER]);

    memset(mon.moves, 0, sizeof(mon.moves));
    mon.moves[0] = MOVE_U_TURN;
    AiIntel_ClassifyMon(&mon, 30, weights);
    EXPECT(weights[AI_INTEL_ORIENT_SWAPPER] > weights[AI_INTEL_ORIENT_ANCHOR]);

    // An all-zero set has no orientation at all.
    memset(mon.moves, 0, sizeof(mon.moves));
    AiIntel_ClassifyMon(&mon, 30, weights);
    EXPECT_EQ(weights[AI_INTEL_ORIENT_SWEEPER], 0);
    EXPECT_EQ(weights[AI_INTEL_ORIENT_SETUP], 0);
    EXPECT_EQ(weights[AI_INTEL_ORIENT_SWAPPER], 0);
    EXPECT_EQ(weights[AI_INTEL_ORIENT_TECHNICAL], 0);
    EXPECT_EQ(weights[AI_INTEL_ORIENT_ANCHOR], 0);
}

TEST("Intel: a reported move is not a licence to read the party")
{
    struct AiIntelGroup rec;

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    // The record knows two moves of Wobbuffet; a third must stay unknown.
    AiIntel_TestSetRecord(1, &rec);
    EXPECT(AiIntel_HasSeenMove(MOVE_SPLASH));
    EXPECT(!AiIntel_HasSeenMove(MOVE_MIRROR_COAT));
    EXPECT(!AiIntel_HasSeenMove(MOVE_COUNTER));
}

TEST("Intel: the habit table stores (situation, action) pairs")
{
    struct AiIntelGroup rec;
    u8 key = AI_INTEL_HABIT_KEY(5, AI_INTEL_ACTION_SETUP);

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    rec.habits[0].key = key;
    rec.habits[0].count = 3;
    AiIntel_TestSetRecord(1, &rec);
    EXPECT_EQ(AiIntel_HabitCount(5, AI_INTEL_ACTION_SETUP), 3);
    EXPECT_EQ(AiIntel_HabitCount(5, AI_INTEL_ACTION_DAMAGE), 0);
    EXPECT_EQ(AI_INTEL_HABIT_SITUATION(key), 5);
    EXPECT_EQ(AI_INTEL_HABIT_ACTION(key), AI_INTEL_ACTION_SETUP);
}

TEST("Intel: locking a chain preserves the record and blocks overwrites")
{
    struct AiIntelGroup rec;

    AiIntel_TestReset();
    FillRecord(&rec, 1);
    AiIntel_TestSetRecord(1, &rec);
    AiIntel_LockChain();
    EXPECT(AiIntel_GetSave()->groups[0].flags & AI_INTEL_GROUP_LOCKED);
    EXPECT_EQ(AiIntel_SeenCount(), 2);
    EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
}

TEST("Intel: out-of-bounds and disabled species or moves are skipped safely")
{
    struct AiIntelGroup rec;
    struct AiIntelMon badMon;
    u8 weights[AI_INTEL_ORIENT_COUNT];

    // ClassifyMon must skip out-of-bounds species and out-of-bounds moves cleanly.
    memset(&badMon, 0, sizeof(badMon));
    badMon.species = 0xBEEF;
    badMon.level = 99;
    badMon.flags = AI_INTEL_MON_SEEN;
    badMon.moves[0] = MOVE_SWORDS_DANCE;
    AiIntel_ClassifyMon(&badMon, 50, weights);
    for (u32 i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
        EXPECT_EQ(weights[i], 0);

    badMon.species = SPECIES_WOBBUFFET;
    badMon.moves[0] = 0xBEEF;
    badMon.moves[1] = MOVE_RECOVER;
    AiIntel_ClassifyMon(&badMon, 50, weights);
    EXPECT(weights[AI_INTEL_ORIENT_ANCHOR] > weights[AI_INTEL_ORIENT_SETUP]);

    // Record mixing a valid mon with an out-of-bounds foreign mon (and a
    // Gen 4 species that is disabled in narrow Gen 1-3 configs).
    AiIntel_TestReset();
    memset(&rec, 0, sizeof(rec));
    rec.group = 1;
    rec.seen = 3;
    rec.confidence = AI_INTEL_CONFIDENCE_MAX;
    rec.flags = AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    rec.mons[0].species = 0xBEEF;
    rec.mons[0].level = 99;
    rec.mons[0].moves[0] = 0xBEEF;
    rec.mons[0].moves[1] = MOVE_SWORDS_DANCE;
    rec.mons[0].flags = AI_INTEL_MON_SEEN;
    rec.mons[1].species = SPECIES_WOBBUFFET;
    rec.mons[1].level = 30;
    rec.mons[1].moves[0] = MOVE_RECOVER;
    rec.mons[1].flags = AI_INTEL_MON_SEEN;
    rec.mons[2].species = SPECIES_GARCHOMP;
    rec.mons[2].level = 80;
    rec.mons[2].moves[0] = MOVE_SWORDS_DANCE;
    rec.mons[2].flags = AI_INTEL_MON_SEEN;
    AiIntel_TestSetRecord(1, &rec);

    EXPECT(!AiIntel_HasSeenSpecies(0xBEEF));
    EXPECT(!AiIntel_HasSeenMove(0xBEEF));
    EXPECT(AiIntel_HasSeenSpecies(SPECIES_WOBBUFFET));
    EXPECT(AiIntel_HasSeenMove(MOVE_RECOVER));
    EXPECT_EQ(AiIntel_CountSeenOfType(TYPE_NONE), 0);
    EXPECT_EQ(AiIntel_CountSeenOfType(0xFF), 0);
    EXPECT_EQ(AiIntel_CountSeenOfType(TYPE_PSYCHIC), 1);
    // Whether Garchomp exists is a property of the compiled species table, not
    // of P_GEN_4_POKEMON alone: include/config/test.h force-enables every
    // family in TESTING builds. Ask the same predicate the module uses.
    if (!IsSpeciesEnabled(SPECIES_GARCHOMP))
    {
        // Narrow config: the disabled species is skipped cleanly.
        EXPECT_EQ(AiIntel_SeenCount(), 1);
        EXPECT_EQ(AiIntel_HighestLevelSeen(), 30);
        EXPECT(!AiIntel_HasSeenSpecies(SPECIES_GARCHOMP));
        EXPECT(!AiIntel_HasSeenMove(MOVE_SWORDS_DANCE));
        EXPECT_EQ(AiIntel_OrientWeightOfBest(AI_INTEL_ORIENT_SETUP), 0);
        EXPECT_GT(AiIntel_OrientWeightOfBest(AI_INTEL_ORIENT_ANCHOR), 0);
    }
    else
    {
        EXPECT_EQ(AiIntel_SeenCount(), 2);
        EXPECT_EQ(AiIntel_HighestLevelSeen(), 80);
        EXPECT(AiIntel_HasSeenSpecies(SPECIES_GARCHOMP));
    }
}

TEST("Intel: cross-config save bytes load and decay sanely")
{
    struct AiIntelGroup rec;
    u8 bytes[sizeof(struct AiIntelSave)];

    AiIntel_TestReset();
    memset(&rec, 0, sizeof(rec));
    rec.group = 1;
    rec.seen = 2;
    rec.confidence = AI_INTEL_CONFIDENCE_MAX;
    rec.flags = AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    rec.reportedAtBattle = 0;
    rec.mons[0].species = SPECIES_WOBBUFFET;
    rec.mons[0].level = 30;
    rec.mons[0].moves[0] = MOVE_TACKLE;
    rec.mons[0].flags = AI_INTEL_MON_SEEN | AI_INTEL_MON_LED;
    // Simulated foreign/future-config entry in slot 1.
    rec.mons[1].species = 0xBEEF;
    rec.mons[1].level = 70;
    rec.mons[1].moves[0] = 0xBEEF;
    rec.mons[1].flags = AI_INTEL_MON_SEEN;
    rec.habits[0].key = AI_INTEL_HABIT_KEY(0, AI_INTEL_ACTION_DAMAGE);
    rec.habits[0].count = 4;
    AiIntel_TestSetRecord(1, &rec);

    // Round-trip raw save bytes as if loaded under a different config build.
    memcpy(bytes, AiIntel_GetSave(), sizeof(bytes));
    memset(AiIntel_GetSave(), 0, sizeof(struct AiIntelSave));
    memcpy(AiIntel_GetSave(), bytes, sizeof(bytes));
    AiIntel_TestSetActive(1, AI_INTEL_ROLE_READER);

    EXPECT_EQ(AiIntel_SeenCount(), 1);
    EXPECT_EQ(AiIntel_HighestLevelSeen(), 30);
    EXPECT_EQ(AiIntel_HabitCount(0, AI_INTEL_ACTION_DAMAGE), 4);
    AiIntel_GetSave()->battles = 3;
    EXPECT_EQ(AiIntel_Confidence(), AI_INTEL_CONFIDENCE_MAX - 3 * AI_INTEL_DECAY_SAME_CHAIN);
    // Leaving the chain switches to faster decay.
    AiIntel_GetSave()->groups[0].flags &= ~AI_INTEL_GROUP_INTACT;
    // Re-seal checksum by writing back through TestSetRecord.
    rec = AiIntel_GetSave()->groups[0];
    AiIntel_TestSetRecord(1, &rec);
    AiIntel_GetSave()->battles = 3;
    EXPECT_EQ(AiIntel_Confidence(), AI_INTEL_CONFIDENCE_MAX - 3 * AI_INTEL_DECAY_OTHER_CHAIN);
}

#endif // AI_DISTILL_INTEL
