#include "global.h"
#include "test/battle.h"

SINGLE_BATTLE_TEST("Move animations do not advance the battle RNG", u32 rngCounter)
{
    bool32 animate;
    PARAMETRIZE { animate = FALSE; }
    PARAMETRIZE { animate = TRUE; }
    FORCE_MOVE_ANIM(animate);
    GIVEN {
        PLAYER(SPECIES_WOBBUFFET);
        OPPONENT(SPECIES_WOBBUFFET);
    } WHEN {
        TURN { MOVE(player, MOVE_FLAIL); }
    } THEN {
        FORCE_MOVE_ANIM(FALSE);
        results[i].rngCounter = gRngValue.ctr;
    } FINALLY {
        EXPECT_EQ(results[0].rngCounter, results[1].rngCounter);
    }
}
