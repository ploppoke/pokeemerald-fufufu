#include "global.h"
#include "battle.h"
#include "main.h"
#include "move.h"

#include "data/moves_info.h"

const u8 *GetMoveName(enum Move moveId)
{
    return gMovesInfo[SanitizeMoveId(moveId)].name;
}

const u8 *GetMoveDescription(enum Move moveId)
{
    moveId = SanitizeMoveId(moveId);
    if (GetMoveEffect(moveId) == EFFECT_PLACEHOLDER)
        return gNotDoneYetDescription;
    return gMovesInfo[moveId].description;
}
