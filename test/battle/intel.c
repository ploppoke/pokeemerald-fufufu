#include "global.h"
#include "test/battle.h"
#include "ai_intel.h"
#include "event_data.h"

// What a crony is allowed to report, exercised through real battles: the
// record is filled by the engine's own hooks (RecordKnownMove and friends) and
// committed at battle end, so a leak would show up here and nowhere else.
#if AI_DISTILL_INTEL

static void SeedReportedMove(u16 species, u16 move, u16 level)
{
    struct AiIntelGroup rec;

    memset(&rec, 0, sizeof(rec));
    rec.seen = 1;
    rec.confidence = AI_INTEL_CONFIDENCE_MAX;
    rec.flags = AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    rec.mons[0].species = species;
    rec.mons[0].level = level;
    rec.mons[0].moves[0] = move;
    rec.mons[0].flags = AI_INTEL_MON_SEEN | AI_INTEL_MON_LED;
    AiIntel_TestSetRecord(1, &rec);
}

SINGLE_BATTLE_TEST("Intel: a crony records the move it saw and nothing else")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_TACKLE, MOVE_BUBBLE, MOVE_GROWL, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(1); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT(AiIntel_HasSeenSpecies(SPECIES_WOBBUFFET));
        EXPECT_EQ(AiIntel_HighestLevelSeen(), 50);
        EXPECT_EQ(AiIntel_SeenCount(), 1);
        EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_BUBBLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_GROWL));
        EXPECT(!AiIntel_HasSeenMove(MOVE_SPLASH));
        EXPECT_EQ(AiIntel_Confidence(), AI_INTEL_CONFIDENCE_MAX);
    }
}

AI_SINGLE_BATTLE_TEST("Intel: an omniscient crony still only reports what was seen")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        AI_FLAGS(AI_FLAG_OMNISCIENT | AI_FLAG_MOVE_OMNISCIENCE);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_TACKLE, MOVE_BUBBLE, MOVE_GROWL, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(1); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_BUBBLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_GROWL));
        EXPECT(!AiIntel_HasSeenMove(MOVE_SPLASH));
    }
}

SINGLE_BATTLE_TEST("Intel: a reported move is revealed to the existing AI")
{
    u32 moveIdx;
    bool32 hasMove = FALSE;

    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_READER);
        SeedReportedMove(SPECIES_WOBBUFFET, MOVE_BUBBLE, 50);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_BUBBLE, MOVE_TACKLE, MOVE_GROWL, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(50); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_SPLASH); }
    } THEN {
        EXPECT(AiIntel_KnowsMove(B_POSITION_PLAYER_LEFT, MOVE_BUBBLE));
        EXPECT(!AiIntel_KnowsMove(B_POSITION_PLAYER_LEFT, MOVE_TACKLE));
        hasMove = FALSE;
        for (moveIdx = 0; moveIdx < MAX_MON_MOVES; moveIdx++)
        {
            if (gBattleHistory->usedMoves[B_POSITION_PLAYER_LEFT][moveIdx] == MOVE_BUBBLE)
                hasMove = TRUE;
        }
        EXPECT(hasMove);
        // The record still belongs to the reporter, not to the player.
        EXPECT(AiIntel_HasSeenMove(MOVE_BUBBLE));
    }
}

SINGLE_BATTLE_TEST("Intel: the habit table records the player's action")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        PLAYER(SPECIES_WOBBUFFET) { Level(5); Moves(MOVE_TACKLE, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(100); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        // Both sides at full HP is situation 0; two damaging moves.
        EXPECT_EQ(AiIntel_HabitCount(0, AI_INTEL_ACTION_DAMAGE), 2);
        EXPECT_EQ(AiIntel_HabitCount(0, AI_INTEL_ACTION_SWITCH), 0);
    }
}

SINGLE_BATTLE_TEST("Intel: a player switch records both lead and switch habit")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_SPLASH); }
        PLAYER(SPECIES_WYNAUT) { Level(25); Moves(MOVE_SPLASH); }
        OPPONENT(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { SWITCH(player, 1); }
    } THEN {
        EXPECT_EQ(AiIntel_SeenCount(), 2);
        EXPECT(AiIntel_HasSeenSpecies(SPECIES_WOBBUFFET));
        EXPECT(AiIntel_HasSeenSpecies(SPECIES_WYNAUT));
        EXPECT_EQ(AiIntel_HabitCount(0, AI_INTEL_ACTION_SWITCH), 1);
    }
}

SINGLE_BATTLE_TEST("Intel: a second crony merges moves without losing seen count")
{
    GIVEN {
        AiIntel_TestReset();
        SeedReportedMove(SPECIES_WOBBUFFET, MOVE_BUBBLE, 50);
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_TACKLE, MOVE_BUBBLE, MOVE_GROWL, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(1); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT_EQ(AiIntel_SeenCount(), 1);
        EXPECT(AiIntel_HasSeenMove(MOVE_BUBBLE));
        EXPECT(AiIntel_HasSeenMove(MOVE_TACKLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_GROWL));
    }
}

SINGLE_BATTLE_TEST("Intel: a locked chain ignores new crony reports")
{
    GIVEN {
        AiIntel_TestReset();
        SeedReportedMove(SPECIES_WOBBUFFET, MOVE_BUBBLE, 50);
        AiIntel_LockChain();
        AiIntel_TestSetGroup(1, AI_INTEL_ROLE_WRITER | AI_INTEL_ROLE_READER);
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_TACKLE, MOVE_BUBBLE, MOVE_GROWL, MOVE_SPLASH); }
        OPPONENT(SPECIES_WYNAUT) { Level(1); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT(AiIntel_HasSeenMove(MOVE_BUBBLE));
        EXPECT(!AiIntel_HasSeenMove(MOVE_TACKLE));
    }
}

// --- A/B: does the boss's trainer id depend on what the cronies saw? -------
//
// The branch itself is authored in PetalburgCity_Gym_EventScript_NormanBattle:
// SETUP weight >= 128 selects TRAINER_NORMAN_COUNTER (a counter-team the
// designer wrote), otherwise TRAINER_NORMAN_1. The AI supplies the read, not
// the team. This reproduces that script's two lines (the same special, the same
// threshold) because a Test Runner battle cannot execute a map script.
// One real crony battle fills the record through the engine's own hooks; the
// three tests below differ only in what the player does or whether the crony's
// report is written, so any difference in the id is caused by the intel.
extern void AiIntelGetOrientationWeight(void);
#define NORMAN_COUNTER_THRESHOLD 128
// A writer in the compiled region's first gym chain: Randall (Petalburg) in
// Emerald, Camper Liam (Pewter) in FRLG. The decision under test is the
// orientation threshold, which is region-independent.
#if IS_FRLG
#define AB_WRITER TRAINER_CAMPER_LIAM
#else
#define AB_WRITER TRAINER_RANDALL
#endif

static u16 NormanTrainerChosen(void)
{
    gSpecialVar_0x8004 = AI_INTEL_ORIENT_SETUP;
    AiIntelGetOrientationWeight();
    return gSpecialVar_Result >= NORMAN_COUNTER_THRESHOLD ? TRAINER_NORMAN_COUNTER : TRAINER_NORMAN_1;
}

SINGLE_BATTLE_TEST("Intel A/B: a crony that saw a setup mon sends Norman's counter-team")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetReporting(TRUE);
        AiIntel_TestSetGroup(AiIntel_TrainerGroup(AB_WRITER), AiIntel_TrainerRole(AB_WRITER));
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_SWORDS_DANCE, MOVE_TACKLE); }
        OPPONENT(SPECIES_WOBBUFFET) { Level(100); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_SWORDS_DANCE); }
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT_EQ(AiIntel_SeenCount(), 1);
        EXPECT(AiIntel_OrientWeightOfBest(AI_INTEL_ORIENT_SETUP) >= NORMAN_COUNTER_THRESHOLD);
        EXPECT_EQ(NormanTrainerChosen(), TRAINER_NORMAN_COUNTER);
    }
}

SINGLE_BATTLE_TEST("Intel A/B: the same battle with reporting off leaves Norman on his normal team")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetReporting(FALSE);
        AiIntel_TestSetGroup(AiIntel_TrainerGroup(AB_WRITER), AiIntel_TrainerRole(AB_WRITER));
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_SWORDS_DANCE, MOVE_TACKLE); }
        OPPONENT(SPECIES_WOBBUFFET) { Level(100); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_SWORDS_DANCE); }
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT_EQ(AiIntel_SeenCount(), 0);
        EXPECT_EQ(AiIntel_OrientWeightOfBest(AI_INTEL_ORIENT_SETUP), 0);
        EXPECT_EQ(NormanTrainerChosen(), TRAINER_NORMAN_1);
    }
}

SINGLE_BATTLE_TEST("Intel A/B: a player who never sets up gets Norman's normal team with reporting on")
{
    GIVEN {
        AiIntel_TestReset();
        AiIntel_TestSetReporting(TRUE);
        AiIntel_TestSetGroup(AiIntel_TrainerGroup(AB_WRITER), AiIntel_TrainerRole(AB_WRITER));
        PLAYER(SPECIES_WOBBUFFET) { Level(50); Moves(MOVE_SWORDS_DANCE, MOVE_TACKLE); }
        OPPONENT(SPECIES_WOBBUFFET) { Level(100); Moves(MOVE_SPLASH); }
    } WHEN {
        TURN { MOVE(player, MOVE_TACKLE); }
        TURN { MOVE(player, MOVE_TACKLE); }
    } THEN {
        EXPECT_EQ(AiIntel_SeenCount(), 1);
        EXPECT_EQ(AiIntel_OrientWeightOfBest(AI_INTEL_ORIENT_SETUP), 0);
        EXPECT_EQ(NormanTrainerChosen(), TRAINER_NORMAN_1);
    }
}

#endif // AI_DISTILL_INTEL
