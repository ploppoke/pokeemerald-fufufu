#include "global.h"
#include "battle.h"
#include "battle_ai_distill.h"
#include "battle_ai_util.h"
#include "battle_controllers.h"
#include "constants/battle.h"
#include "constants/battle_ai.h"
#include "constants/moves.h"
#include "pokemon.h"
#include "random.h"
#include "string_util.h"
#include "battle_util.h"
#include "item.h"
#include "constants/abilities.h"
#include "constants/items.h"
#include "constants/hold_effects.h"
#include "constants/species.h"

bool32 AiDistill_IsStudentBattler(enum BattlerId battler)
{
#if AI_DISTILL_STUDENT
  #if TESTING
    // The contract suite must exercise the student for every AI test, so the
    // test build enables it for all battlers.
    return TRUE;
  #else
    // Shipping build: off by default, enabled per trainer by the
    // AI_FLAG_DISTILL_STUDENT flag in the trainer's AI flags. The hand-written
    // tutor stays compiled and takes over for every other trainer.
    return (gAiThinkingStruct->aiFlags[battler] & AI_FLAG_DISTILL_STUDENT) != 0;
  #endif
#else
    return FALSE;
#endif
}

// ---------------------------------------------------------------------------
// Clean reveal tracking & blind-by-default observation
// ---------------------------------------------------------------------------

struct AiDistillMonReveal
{
    u8  wasSeen;
    u8  level;
    u8  moveKnownMask;
    u8  pad;
    u16 species;
    u16 lastHp;
    u16 maxHp;
    u16 moves[MAX_MON_MOVES];
    u16 ability;
    u16 item;
    u16 holdEffect;
};

static EWRAM_DATA struct AiDistillMonReveal sReveal[2][AI_DISTILL_PARTY_SIZE];

static u8 AiDistill_SideIndex(enum BattlerId battler)
{
    return GetBattlerSide(battler) == B_SIDE_PLAYER ? 0 : 1;
}

void AiDistill_ResetReveals(void)
{
    memset(sReveal, 0, sizeof(sReveal));
}

void AiDistill_NoteRevealSwitchIn(enum BattlerId battler)
{
    u8 side, slot;
    struct BattlePokemon *mon;
    struct AiDistillMonReveal *rv;

    if (battler >= MAX_BATTLERS_COUNT)
        return;
    side = AiDistill_SideIndex(battler);
    slot = gBattlerPartyIndexes[battler];
    if (slot >= AI_DISTILL_PARTY_SIZE)
        return;
    mon = &gBattleMons[battler];
    if (mon->species == SPECIES_NONE)
        return;
    rv = &sReveal[side][slot];
    rv->wasSeen = 1;
    rv->species = mon->species;
    rv->level = mon->level;
    rv->lastHp = mon->hp;
    rv->maxHp = mon->maxHP;
}

void AiDistill_NoteRevealMove(enum BattlerId battler, u16 move)
{
    u8 side, slot;
    u32 i;
    struct AiDistillMonReveal *rv;

    if (battler >= MAX_BATTLERS_COUNT || move == MOVE_NONE || move >= MOVES_COUNT_ALL)
        return;
    side = AiDistill_SideIndex(battler);
    slot = gBattlerPartyIndexes[battler];
    if (slot >= AI_DISTILL_PARTY_SIZE)
        return;
    AiDistill_NoteRevealSwitchIn(battler);
    rv = &sReveal[side][slot];
    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        if (rv->moves[i] == move)
        {
            rv->moveKnownMask |= (u8)(1u << i);
            return;
        }
    }
    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        if (rv->moves[i] == MOVE_NONE)
        {
            rv->moves[i] = move;
            rv->moveKnownMask |= (u8)(1u << i);
            return;
        }
    }
}

void AiDistill_NoteRevealAbility(enum BattlerId battler, u16 ability)
{
    u8 side, slot;

    if (battler >= MAX_BATTLERS_COUNT || ability == ABILITY_NONE || ability >= ABILITIES_COUNT)
        return;
    side = AiDistill_SideIndex(battler);
    slot = gBattlerPartyIndexes[battler];
    if (slot >= AI_DISTILL_PARTY_SIZE)
        return;
    AiDistill_NoteRevealSwitchIn(battler);
    sReveal[side][slot].ability = ability;
}

void AiDistill_NoteRevealItem(enum BattlerId battler, u16 item, u16 holdEffect)
{
    u8 side, slot;

    if (battler >= MAX_BATTLERS_COUNT)
        return;
    side = AiDistill_SideIndex(battler);
    slot = gBattlerPartyIndexes[battler];
    if (slot >= AI_DISTILL_PARTY_SIZE)
        return;
    AiDistill_NoteRevealSwitchIn(battler);
    if (item != ITEM_NONE && item < ITEMS_COUNT)
        sReveal[side][slot].item = item;
    if (holdEffect != HOLD_EFFECT_NONE)
        sReveal[side][slot].holdEffect = holdEffect;
}

// Computes canonical stat estimates purely from (species, level, statIndex, spreadKind),
// never reading an opponent's hidden IVs, EVs or Nature.
// statIndex: 0=Atk, 1=Def, 2=Spe, 3=SpA, 4=SpD, 5=HP
// spreadKind: 0=balanced (IV=31, EV=84, neutral), 1=sweeper/fast, 2=bulky/anchor, 3=low
u16 AiDistill_EstimateCanonicalStat(u16 species, u8 level, u8 statIndex, u8 spreadKind)
{
    u32 base = 80;
    u32 iv = 31;
    u32 ev4 = 0;
    u32 naturePct = 100;
    u32 val;

    if (species == SPECIES_NONE || species >= NUM_SPECIES)
        return 50;
    if (level == 0)
        level = 50;

    switch (statIndex)
    {
    case 0: base = gSpeciesInfo[species].baseAttack; break;
    case 1: base = gSpeciesInfo[species].baseDefense; break;
    case 2: base = gSpeciesInfo[species].baseSpeed; break;
    case 3: base = gSpeciesInfo[species].baseSpAttack; break;
    case 4: base = gSpeciesInfo[species].baseSpDefense; break;
    default: base = gSpeciesInfo[species].baseHP; break;
    }

    if (spreadKind == 0) // Canonical standard spread (252 Spe, split Atk/SpA, 0 Def/SpD)
    {
        if (statIndex == 2)
            ev4 = 63;
        else if (statIndex == 0 || statIndex == 3)
            ev4 = 32;
        else if (statIndex == 5)
            ev4 = 1;
        else
            ev4 = 0;
    }
    else if (spreadKind == 1) // Offensive / Sweeper
    {
        if (statIndex == 2)
        {
            ev4 = 63;
            naturePct = 110;
        }
        else if (statIndex == 0 && gSpeciesInfo[species].baseAttack >= gSpeciesInfo[species].baseSpAttack)
        {
            ev4 = 63;
            naturePct = 105;
        }
        else if (statIndex == 3 && gSpeciesInfo[species].baseSpAttack > gSpeciesInfo[species].baseAttack)
        {
            ev4 = 63;
            naturePct = 105;
        }
        else
        {
            ev4 = 0;
        }
    }
    else if (spreadKind == 2) // Bulky / Anchor
    {
        if (statIndex == 1 || statIndex == 4 || statIndex == 5)
        {
            ev4 = 48;
            if (statIndex == 1 || statIndex == 4)
                naturePct = 108;
        }
        else
        {
            ev4 = 0;
        }
    }
    else if (spreadKind == 3) // Uninvested
    {
        iv = 15;
        ev4 = 0;
    }

    if (statIndex == 5)
    {
        if (species == SPECIES_SHEDINJA)
            return 1;
        return (u16)(((2 * base + iv + ev4) * level) / 100 + level + 10);
    }
    val = ((2 * base + iv + ev4) * level) / 100 + 5;
    val = (val * naturePct) / 100;
    return (u16)(val > 0 ? val : 1);
}

static enum Ability AiDistill_SingleSpeciesAbility(u16 species)
{
    enum Ability a0, a1, a2;
    if (species == SPECIES_NONE || species >= NUM_SPECIES)
        return ABILITY_NONE;
    a0 = GetSpeciesAbility(species, 0);
    a1 = GetSpeciesAbility(species, 1);
    a2 = GetSpeciesAbility(species, 2);
    if (a0 != ABILITY_NONE && (a1 == ABILITY_NONE || a1 == a0) && (a2 == ABILITY_NONE || a2 == a0))
        return a0;
    return ABILITY_NONE;
}

static void AiDistill_FillMonObs(struct AiDistillMonObs *obs, enum BattlerId battler, enum BattlerId viewer)
{
    struct BattlePokemon *mon = &gBattleMons[battler];
    struct Pokemon *party = GetBattlerParty(battler);
    u64 viewerFlags = gAiThinkingStruct->aiFlags[viewer];
    bool32 isOwn = IsBattlerAlly(battler, viewer);
    bool32 knowAll = isOwn || ((viewerFlags & AI_FLAG_OMNISCIENT) != 0);
    bool32 knowMoves = knowAll || ((viewerFlags & AI_FLAG_MOVE_OMNISCIENCE) != 0);
    bool32 knowAbility = knowAll || ((viewerFlags & AI_FLAG_ABILITY_OMNISCIENCE) != 0);
    bool32 knowItem = knowAll || ((viewerFlags & AI_FLAG_ITEM_OMNISCIENCE) != 0);
    bool32 knowParty = knowAll || ((viewerFlags & AI_FLAG_KNOW_OPPONENT_PARTY) != 0);
    bool32 assumeStab = !isOwn && ((viewerFlags & AI_FLAG_ASSUME_STAB) != 0);
    bool32 assumeStatus = !isOwn && ((viewerFlags & AI_FLAG_ASSUME_STATUS_MOVES) != 0);
    u8 side = AiDistill_SideIndex(battler);
    u8 partyIdx = gBattlerPartyIndexes[battler];
    const struct AiDistillMonReveal *rv;
    u32 i, j;

    if (IsBattlerAlive(battler))
        AiDistill_NoteRevealSwitchIn(battler);
    rv = (partyIdx < AI_DISTILL_PARTY_SIZE) ? &sReveal[side][partyIdx] : &sReveal[side][0];

    memset(obs, 0, sizeof(*obs));
    obs->species = mon->species;
    obs->level = mon->level;
    obs->hp = mon->hp;
    obs->maxHp = mon->maxHP;
    if (knowAll)
    {
        obs->stats[0] = mon->attack;
        obs->stats[1] = mon->defense;
        obs->stats[2] = mon->speed;
        obs->stats[3] = mon->spAttack;
        obs->stats[4] = mon->spDefense;
    }
    else
    {
        for (i = 0; i < 5; i++)
            obs->stats[i] = AiDistill_EstimateCanonicalStat(mon->species, mon->level, (u8)i, 0);
    }

    obs->boosts[0] = mon->statStages[STAT_ATK];
    obs->boosts[1] = mon->statStages[STAT_DEF];
    obs->boosts[2] = mon->statStages[STAT_SPEED];
    obs->boosts[3] = mon->statStages[STAT_SPATK];
    obs->boosts[4] = mon->statStages[STAT_SPDEF];
    obs->typeCount = 1 + (mon->types[1] != mon->types[0]);
    obs->types[0] = mon->types[0];
    obs->types[1] = mon->types[1];
    obs->types[2] = mon->types[2];
    obs->status1 = mon->status1;
    obs->onField = IsBattlerAlive(battler);
    obs->partyIndex = partyIdx;

    if (knowMoves)
    {
        for (i = 0; i < MAX_MON_MOVES; i++)
        {
            u16 mv = (mon->moves[i] < MOVES_COUNT_ALL) ? mon->moves[i] : MOVE_NONE;
            obs->moveIds[i] = mv;
            if (mv != MOVE_NONE)
                obs->moveKnownMask |= (u8)(1u << i);
        }
    }
    else
    {
        for (i = 0; i < MAX_MON_MOVES; i++)
        {
            if ((rv->moveKnownMask & (1u << i)) && rv->moves[i] != MOVE_NONE && rv->moves[i] < MOVES_COUNT_ALL)
            {
                obs->moveIds[i] = rv->moves[i];
                obs->moveKnownMask |= (u8)(1u << i);
            }
        }
        if (assumeStab || assumeStatus)
        {
            for (i = 0; i < MAX_MON_MOVES; i++)
            {
                u16 mv = mon->moves[i];
                bool32 include = FALSE;
                if (mv == MOVE_NONE || mv >= MOVES_COUNT_ALL)
                    continue;
                if (assumeStab && GetMovePower(mv) != 0 && IsSpeciesOfType(mon->species, GetMoveType(mv)))
                    include = TRUE;
                if (assumeStatus && IsBattleMoveStatus(mv))
                    include = TRUE;
                if (include)
                {
                    bool32 present = FALSE;
                    for (j = 0; j < MAX_MON_MOVES; j++)
                    {
                        if (obs->moveIds[j] == mv)
                        {
                            present = TRUE;
                            break;
                        }
                    }
                    if (!present)
                    {
                        for (j = 0; j < MAX_MON_MOVES; j++)
                        {
                            if (obs->moveIds[j] == MOVE_NONE)
                            {
                                obs->moveIds[j] = mv;
                                obs->moveKnownMask |= (u8)(1u << j);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    if (mon->volatiles.overwrittenAbility != ABILITY_NONE)
    {
        obs->ability = mon->volatiles.overwrittenAbility;
        obs->abilityKnown = 1;
    }
    else if (knowAbility || (assumeStab && ASSUME_STAB_SEES_ABILITY))
    {
        obs->ability = GetBattlerAbilityIgnoreMoldBreaker(battler);
        obs->abilityKnown = 1;
    }
    else if (rv->ability != ABILITY_NONE)
    {
        obs->ability = rv->ability;
        obs->abilityKnown = 1;
    }
    else
    {
        enum Ability singleAb = AiDistill_SingleSpeciesAbility(mon->species);
        obs->ability = singleAb;
        obs->abilityKnown = (singleAb != ABILITY_NONE);
    }

    if (knowItem)
    {
        obs->item = mon->item;
        obs->itemKnown = 1;
    }
    else if (rv->item != ITEM_NONE)
    {
        obs->item = rv->item;
        obs->itemKnown = 1;
    }
    else
    {
        obs->item = ITEM_NONE;
        obs->itemKnown = 0;
    }

    for (i = 0; i < AI_DISTILL_PARTY_SIZE; i++)
    {
        u16 realSpec = GetMonData(&party[i], MON_DATA_SPECIES);
        u16 realHp = GetMonData(&party[i], MON_DATA_HP);
        u16 realMax = GetMonData(&party[i], MON_DATA_MAX_HP);
        bool32 slotOnField = FALSE;

        if (realSpec != SPECIES_NONE && realHp != 0)
            obs->partyAlive++;

        for (j = 0; j < gBattlersCount && j < AI_DISTILL_MAX_BATTLERS; j++)
        {
            if (AiDistill_SideIndex(j) == side && IsBattlerAlive(j) && gBattlerPartyIndexes[j] == i)
            {
                slotOnField = TRUE;
                break;
            }
        }

        if (knowParty || slotOnField)
        {
            obs->partySpecies[i] = realSpec;
            obs->partyHp[i] = realHp;
            obs->partyMaxHp[i] = realMax;
        }
        else if (sReveal[side][i].wasSeen)
        {
            obs->partySpecies[i] = sReveal[side][i].species;
            obs->partyMaxHp[i] = sReveal[side][i].maxHp;
            obs->partyHp[i] = (realHp == 0) ? 0 : sReveal[side][i].lastHp;
        }
        else
        {
            obs->partySpecies[i] = SPECIES_NONE;
            obs->partyHp[i] = 0;
            obs->partyMaxHp[i] = 0;
        }
    }

    obs->volConfused = mon->volatiles.confusionTimer;
    obs->volFlinch = mon->volatiles.flinched;
    obs->volSubstitute = mon->volatiles.substitute;
    obs->volLeechSeed = mon->volatiles.leechSeed;
    obs->volTrapped = mon->volatiles.escapePrevention;
    obs->volTaunt = mon->volatiles.tauntTimer;
    obs->volEncore = mon->volatiles.encoreTimer;
    obs->volProtectUses = mon->volatiles.consecutiveMoveUses;
    obs->volYawn = mon->volatiles.yawn;
    obs->volPerishTimer = mon->volatiles.perishSongTimer;
    obs->volCursed = mon->volatiles.cursed;
    obs->volSaltCure = mon->volatiles.saltCure;
    obs->volSemiInvulnerable = mon->volatiles.semiInvulnerable;
    obs->volFocusEnergy = mon->volatiles.focusEnergy;
    obs->volAquaRing = mon->volatiles.aquaRing;
    obs->volBide = mon->volatiles.bideTurns;
    obs->volDestinyBond = mon->volatiles.destinyBond;
    obs->volDisableTimer = mon->volatiles.disableTimer;
    obs->volEncoreTimer = mon->volatiles.encoreTimer;
}

void AiDistill_BuildObservation(struct AiDistillObs *obs, enum BattlerId battler)
{
    u32 i, j;
    u64 viewerFlags = gAiThinkingStruct->aiFlags[battler];
    bool32 knowAll = (viewerFlags & AI_FLAG_OMNISCIENT) != 0;

    memset(obs, 0, sizeof(*obs));
    obs->turn = gBattleTurnCounter;
    obs->battler = battler;
    obs->battlersCount = gBattlersCount;
    obs->doubles = IsDoubleBattle();
    obs->weather = AI_GetWeather();
    obs->terrain = gFieldTimers.terrain;
    obs->moveLimitations = gAiLogicData->moveLimitations[battler];
    obs->usableGimmick = gBattleStruct->gimmick.usableGimmick[battler];
    obs->sideStatus[0] = gSideStatuses[B_SIDE_PLAYER];
    obs->sideStatus[1] = gSideStatuses[B_SIDE_OPPONENT];

    for (i = 0; i < gBattlersCount && i < AI_DISTILL_MAX_BATTLERS; i++)
    {
        if (IsBattlerAlive(i))
            obs->presence |= 1u << i;
        AiDistill_FillMonObs(&obs->mons[i], i, battler);
        obs->speedOrder[i] = 0;
    }

    for (i = 0; i < gBattlersCount && i < AI_DISTILL_MAX_BATTLERS; i++)
    {
        u8 rank = 0;
        for (j = 0; j < gBattlersCount && j < AI_DISTILL_MAX_BATTLERS; j++)
            if (j != i && obs->mons[j].stats[2] > obs->mons[i].stats[2])
                rank++;
        obs->speedOrder[i] = rank;
    }

    for (i = 0; i < MAX_MON_MOVES; i++)
    {
        struct AiDistillMoveObs *m = &obs->moves[i];
        u16 move = gBattleMons[battler].moves[i];
        u32 targetCount = 0;

        m->move = move;
        m->usable = !((gAiLogicData->moveLimitations[battler] & (1u << i)) || move == MOVE_NONE || gBattleMons[battler].pp[i] == 0);
        if (move == MOVE_NONE)
            continue;
        m->category = GetMoveCategory(move);
        m->isStatus = m->category == DAMAGE_CATEGORY_STATUS;
        m->effect = GetMoveEffect(move);
        m->priority = GetBattleMovePriority(battler, GetBattlerAbility(battler), move);

        for (j = 0; j < MAX_BATTLERS_COUNT; j++)
        {
            if (j == battler || !IsBattlerAlive(j))
                continue;
            if (!IsBattlerAlly(j, battler))
            {
                m->targets[targetCount] = j;
                if (knowAll)
                {
                    m->dmgMin[targetCount] = gAiLogicData->simulatedDmg[battler][j][i].minimum;
                    m->dmgMedian[targetCount] = gAiLogicData->simulatedDmg[battler][j][i].median;
                    m->dmgMax[targetCount] = gAiLogicData->simulatedDmg[battler][j][i].maximum;
                    m->effectiveness[targetCount] = gAiLogicData->effectiveness[battler][j][i];
                    m->accuracy[targetCount] = gAiLogicData->moveAccuracy[battler][j][i];
                }
                else if (m->isStatus)
                {
                    m->dmgMin[targetCount] = 0;
                    m->dmgMedian[targetCount] = 0;
                    m->dmgMax[targetCount] = 0;
                    m->effectiveness[targetCount] = UQ_4_12(1.0);
                    m->accuracy[targetCount] = GetMoveAccuracy(move) > 0 ? min(100, GetMoveAccuracy(move)) : 100;
                }
                else
                {
                    // Compute damage against scrubbed canonical opponent state so
                    // observation move numbers never leak opponent IVs/EVs/Nature,
                    // hidden ability or hidden item.
                    struct BattlePokemon savedMon = gBattleMons[j];
                    enum Ability savedLogicAb = gAiLogicData->abilities[j];
                    enum Item savedLogicItem = gAiLogicData->items[j];
                    enum HoldEffect savedLogicHe = gAiLogicData->holdEffects[j];
                    struct Sfc32State savedRng = gRngValue;
                    struct AiCalcValues calc;
                    struct SimulatedDamage simDmg;
                    enum Ability belAb = obs->mons[j].abilityKnown
                        ? obs->mons[j].ability
                        : GetSpeciesAbility(obs->mons[j].species, 0);
                    enum Item belItem = obs->mons[j].itemKnown ? obs->mons[j].item : ITEM_NONE;

                    gBattleMons[j].attack = obs->mons[j].stats[0];
                    gBattleMons[j].defense = obs->mons[j].stats[1];
                    gBattleMons[j].speed = obs->mons[j].stats[2];
                    gBattleMons[j].spAttack = obs->mons[j].stats[3];
                    gBattleMons[j].spDefense = obs->mons[j].stats[4];
                    gBattleMons[j].ability = belAb;
                    gBattleMons[j].item = belItem;
                    gAiLogicData->abilities[j] = belAb;
                    gAiLogicData->items[j] = belItem;
                    gAiLogicData->holdEffects[j] = (belItem != ITEM_NONE) ? GetItemHoldEffect(belItem) : HOLD_EFFECT_NONE;

                    memset(&calc, 0, sizeof(calc));
                    calc.move = move;
                    calc.weather = obs->weather;
                    calc.terrain = obs->terrain;
                    calc.gimmickAtk = obs->usableGimmick;
                    simDmg = AI_CalcDamage(&calc, battler, j);

                    m->dmgMin[targetCount] = simDmg.minimum;
                    m->dmgMedian[targetCount] = simDmg.median;
                    m->dmgMax[targetCount] = simDmg.maximum;
                    m->effectiveness[targetCount] = calc.typeEffectiveness;
                    m->accuracy[targetCount] = GetMoveAccuracy(move) > 0 ? min(100, GetMoveAccuracy(move)) : 100;

                    gBattleMons[j] = savedMon;
                    gAiLogicData->abilities[j] = savedLogicAb;
                    gAiLogicData->items[j] = savedLogicItem;
                    gAiLogicData->holdEffects[j] = savedLogicHe;
                    gRngValue = savedRng;
                }
                targetCount++;
                if (targetCount >= 2)
                    break;
            }
        }
        m->targetCount = targetCount;
    }
}
