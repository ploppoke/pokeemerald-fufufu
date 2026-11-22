#include "global.h"
#include "ai_intel.h"
#include "battle.h"
#include "battle_setup.h"
#include "battle_ai_record.h"
#include "event_data.h"
#include "item.h"
#include "move.h"
#include "pokemon.h"
#include "string_util.h"
#include "constants/battle.h"
#include "constants/map_groups.h"
#include "constants/opponents.h"

#if AI_DISTILL_INTEL
#if IS_FRLG
#include "data/ai_intel_groups_frlg.h"
#else
#include "data/ai_intel_groups.h"
#endif
#include "data/ai_intel_orientation_table.h"
#endif

// Crony intel. See docs/tutorials/ai_intel.md for the author-facing description.
// Everything here is compiled out when AI_DISTILL_INTEL is 0 except the script
// specials, which then answer "nothing known" so an authored branch falls
// through unchanged.

#define AI_INTEL_SAVE_MAGIC  0x4941 // 'AI'
#define AI_INTEL_GROUP_MAGIC 0x4947 // 'IG'
#define AI_INTEL_SEEN_SLOTS  PARTY_SIZE

#if AI_DISTILL_INTEL

// What one crony observed this battle, before it is merged into the save.
struct AiIntelObsMon
{
    u16 species;
    u16 moves[MAX_MON_MOVES];
    u16 ability;
    u8 level;
    u8 itemEffect;
    u8 flags;
    u8 slot;
};

EWRAM_DATA static struct
{
    u8 active;    // a chain was resolved for this battle
    u8 committed; // the observation has been written
    u8 group;
    u8 role;
    u8 count;
    u8 led;
    u8 orderMask;
    u8 habitUsed;
    u8 habitKeys[AI_INTEL_HABIT_SLOTS];
    u8 habitCounts[AI_INTEL_HABIT_SLOTS];
    struct AiIntelObsMon mons[AI_INTEL_SEEN_SLOTS];
} sObs = {0};

#if TESTING
EWRAM_DATA static u8 sTestGroup = 0; // forced chain for battle-path tests
EWRAM_DATA static u8 sTestNoReport = 0; // test arm: crony reports are not written
EWRAM_DATA static u8 sTestRole = 0;
#endif

EWRAM_DATA static struct AiIntelSave sSaveFallback = {0};

static struct AiIntelSave *Save(void)
{
    if (gSaveBlock1Ptr == NULL)
        return &sSaveFallback;
    return &gSaveBlock1Ptr->aiIntel;
}

static u16 CurrentMapId(void)
{
    if (gSaveBlock1Ptr == NULL)
        return 0;
    return (gSaveBlock1Ptr->location.mapNum | (gSaveBlock1Ptr->location.mapGroup << 8));
}

static bool32 IsTrainerBattle(void)
{
    if (!(gBattleTypeFlags & BATTLE_TYPE_TRAINER))
        return FALSE;
#if TESTING
    if (sTestGroup != 0)
        return TRUE;
#endif
    if (gBattleTypeFlags & (BATTLE_TYPE_LINK | BATTLE_TYPE_RECORDED))
        return FALSE;
    return TRUE;
}

static struct AiIntelGroup *FindGroup(u8 group)
{
    struct AiIntelSave *save = Save();

    if (save->magic != AI_INTEL_SAVE_MAGIC)
        return NULL;
    for (u32 i = 0; i < AI_INTEL_SAVED_GROUPS; i++)
    {
        struct AiIntelGroup *rec = &save->groups[i];

        if (rec->magic == AI_INTEL_GROUP_MAGIC && rec->group == group && rec->version == AI_INTEL_RECORD_VERSION)
            return rec;
    }
    return NULL;
}

static struct AiIntelGroup *ClaimGroup(u8 group)
{
    struct AiIntelSave *save = Save();
    struct AiIntelGroup *empty = NULL;
    struct AiIntelGroup *victim = NULL;

    if (save->magic != AI_INTEL_SAVE_MAGIC)
    {
        memset(save, 0, sizeof(*save));
        save->magic = AI_INTEL_SAVE_MAGIC;
        save->version = AI_INTEL_RECORD_VERSION;
    }
    for (u32 i = 0; i < AI_INTEL_SAVED_GROUPS; i++)
    {
        struct AiIntelGroup *rec = &save->groups[i];

        if (rec->magic == AI_INTEL_GROUP_MAGIC && rec->group == group && rec->version == AI_INTEL_RECORD_VERSION)
            return rec;
        if (rec->magic != AI_INTEL_GROUP_MAGIC)
        {
            if (empty == NULL)
                empty = rec;
        }
        else if (victim == NULL || rec->confidence < victim->confidence)
        {
            victim = rec;
        }
    }
    if (empty != NULL)
    {
        memset(empty, 0, sizeof(*empty));
        if (save->used < 255)
            save->used++;
        return empty;
    }
    memset(victim, 0, sizeof(*victim));
    return victim;
}

static u8 GroupChecksum(const struct AiIntelGroup *rec)
{
    const u8 *bytes = (const u8 *)rec;
    u8 sum = 0;
    u32 i;

    // The checksum field itself is skipped so the value is stable.
    for (i = 0; i < __builtin_offsetof(struct AiIntelGroup, checksum); i++)
        sum = (sum << 1 | sum >> 7) ^ bytes[i];
    return sum;
}

static void FixGroupChecksum(struct AiIntelGroup *rec)
{
    rec->checksum = GroupChecksum(rec);
}

static bool32 GroupIsValid(const struct AiIntelGroup *rec)
{
    if (rec->magic != AI_INTEL_GROUP_MAGIC || rec->version != AI_INTEL_RECORD_VERSION)
        return FALSE;
    return rec->checksum == GroupChecksum(rec);
}

static u8 CurrentMapGroup(void)
{
    u16 map = CurrentMapId();

    if (gSaveBlock1Ptr == NULL)
        return 0;
    for (u32 i = 0; i < AI_INTEL_GROUP_MAP_COUNT; i++)
    {
        if (sAiIntelGroupMaps[i].mapId == map)
            return sAiIntelGroupMaps[i].group;
    }
    return 0;
}

static bool32 MapBelongsToGroup(u8 group)
{
    u16 map = CurrentMapId();

    if (gSaveBlock1Ptr == NULL)
        return FALSE;
    for (u32 i = 0; i < AI_INTEL_GROUP_MAP_COUNT; i++)
    {
        if (sAiIntelGroupMaps[i].mapId == map)
            return sAiIntelGroupMaps[i].group == group;
    }
    return FALSE;
}

// Confidence as of now: decayed by every battle fought since the report.
static u8 DecayedConfidence(const struct AiIntelGroup *rec)
{
    struct AiIntelSave *save = Save();
    u32 gap = save->battles > rec->reportedAtBattle ? save->battles - rec->reportedAtBattle : 0;
    u32 rate = (rec->flags & AI_INTEL_GROUP_INTACT) ? AI_INTEL_DECAY_SAME_CHAIN : AI_INTEL_DECAY_OTHER_CHAIN;
    u32 lost = gap * rate;

    if (lost >= rec->confidence)
        return 0;
    return rec->confidence - lost;
}

static struct AiIntelObsMon *FindObsBySlot(u8 slot)
{
    for (u32 i = 0; i < sObs.count; i++)
    {
        if (sObs.mons[i].slot == slot)
            return &sObs.mons[i];
    }
    return NULL;
}

static struct AiIntelObsMon *AddObs(u8 slot, u16 species, u8 level)
{
    struct AiIntelObsMon *mon = FindObsBySlot(slot);

    if (mon != NULL)
        return mon;
    if (sObs.count >= AI_INTEL_SEEN_SLOTS)
        return NULL;
    mon = &sObs.mons[sObs.count++];
    memset(mon, 0, sizeof(*mon));
    mon->slot = slot;
    mon->species = species;
    mon->level = level;
    mon->flags = AI_INTEL_MON_SEEN;
    sObs.orderMask |= 1u << slot;
    if (sObs.count == 1)
    {
        mon->flags |= AI_INTEL_MON_LED;
        sObs.led = slot;
    }
    return mon;
}

static u8 HpBand(u32 battler)
{
    u32 max = gBattleMons[battler].maxHP;
    u32 hp = gBattleMons[battler].hp;

    if (max == 0)
        return 0;
    if (hp * 3 <= max)
        return 2;
    if (hp * 3 <= max * 2)
        return 1;
    return 0;
}

static bool32 IsValidIntelSpecies(u16 species)
{
    return species != SPECIES_NONE && species < NUM_SPECIES && IsSpeciesEnabled(species);
}

static bool32 IsValidIntelMove(u16 move)
{
    if (move == MOVE_NONE || move >= MOVES_COUNT_ALL)
        return FALSE;
    return gMovesInfo[move].effect != EFFECT_PLACEHOLDER;
}

static u8 ActionClass(u16 move)
{
    if (!IsValidIntelMove(move))
        return AI_INTEL_ACTION_STATUS;
    if (GetMovePower(move) > 0)
        return AI_INTEL_ACTION_DAMAGE;
    if (GetMoveEffect(move) == EFFECT_STAT_CHANGE && GetMoveTarget(move) == TARGET_USER)
        return AI_INTEL_ACTION_SETUP;
    return AI_INTEL_ACTION_STATUS;
}

// Record one (situation, action) pair for the habit table. Only public state
// goes in: both actives' HP bands.
static void ObserveHabit(u32 battler, u8 action)
{
    u8 situation = (HpBand(battler) << 2) | HpBand(battler ^ 1);
    u8 key = AI_INTEL_HABIT_KEY(situation, action);

    for (u32 i = 0; i < sObs.habitUsed; i++)
    {
        if (sObs.habitKeys[i] == key)
        {
            if (sObs.habitCounts[i] < 255)
                sObs.habitCounts[i]++;
            return;
        }
    }
    if (sObs.habitUsed < AI_INTEL_HABIT_SLOTS)
    {
        sObs.habitKeys[sObs.habitUsed] = key;
        sObs.habitCounts[sObs.habitUsed] = 1;
        sObs.habitUsed++;
    }
}

static u8 SpeedTell(u32 battler)
{
    u32 other = battler ^ 1; // battler ids are positions: player/opponent pairs differ in bit 0
    u32 mine, theirs;

    if (!gBattleResults.battleTurnCounter)
        return 0;
    if (gBattleMons[other].hp == 0)
        return 0;
    mine = gBattleMons[other].speed;
    theirs = gBattleMons[battler].speed;
    if (theirs > mine)
        return 1;
    if (theirs < mine)
        return 2;
    return 3;
}

static u8 DamageBand(u32 battler)
{
    u32 max = gBattleMons[battler].maxHP;
    u32 lost;

    if (max == 0 || gBattleMons[battler].hp >= max)
        return 0;
    lost = (max - gBattleMons[battler].hp) * 4 / max;
    if (lost >= 3)
        return 3;
    if (lost >= 2)
        return 2;
    if (lost >= 1)
        return 1;
    return 1; // any HP lost at all is at least the lowest band
}

static void MergeObsIntoGroup(struct AiIntelGroup *rec)
{
    struct AiIntelSave *save = Save();

    rec->magic = AI_INTEL_GROUP_MAGIC;
    rec->group = sObs.group;
    rec->version = AI_INTEL_RECORD_VERSION;
    rec->flags |= AI_INTEL_GROUP_INTACT | AI_INTEL_GROUP_FULL;
    for (u32 i = 0; i < sObs.count; i++)
    {
        const struct AiIntelObsMon *obs = &sObs.mons[i];
        struct AiIntelMon *dst = NULL;

        for (u32 m = 0; m < PARTY_SIZE; m++)
        {
            if (rec->mons[m].species == obs->species)
            {
                dst = &rec->mons[m];
                break;
            }
        }
        if (dst == NULL)
        {
            for (u32 m = 0; m < PARTY_SIZE; m++)
            {
                if (rec->mons[m].species == SPECIES_NONE)
                {
                    dst = &rec->mons[m];
                    break;
                }
            }
        }
        if (dst == NULL)
            continue;
        if (dst->species == SPECIES_NONE)
        {
            dst->species = obs->species;
            dst->level = obs->level;
            dst->flags = 0;
        }
        else if (obs->level > dst->level)
        {
            dst->level = obs->level;
        }
        dst->flags |= (obs->flags & (AI_INTEL_MON_SEEN | AI_INTEL_MON_LED));
        // Union of revealed moves; the newest information wins a full list.
        for (u32 mv = 0; mv < MAX_MON_MOVES; mv++)
        {
            if (obs->moves[mv] == MOVE_NONE)
                continue;
            for (u32 slot = 0; slot < MAX_MON_MOVES; slot++)
            {
                if (dst->moves[slot] == obs->moves[mv])
                    break;
                if (dst->moves[slot] == MOVE_NONE)
                {
                    dst->moves[slot] = obs->moves[mv];
                    break;
                }
            }
        }
        if (obs->flags & AI_INTEL_MON_ABILITY_KNOWN)
        {
            dst->ability = obs->ability;
            dst->flags |= AI_INTEL_MON_ABILITY_KNOWN;
        }
        if (obs->flags & AI_INTEL_MON_ITEM_KNOWN)
        {
            dst->itemEffect = obs->itemEffect;
            dst->flags |= AI_INTEL_MON_ITEM_KNOWN;
        }
        if ((obs->flags & AI_INTEL_MON_SPEED_MASK) != 0)
            dst->flags = (dst->flags & ~AI_INTEL_MON_SPEED_MASK) | (obs->flags & AI_INTEL_MON_SPEED_MASK);
        else if ((dst->flags & AI_INTEL_MON_SPEED_MASK) == 0)
            dst->flags |= (obs->flags & AI_INTEL_MON_SPEED_MASK);
        if ((obs->flags & AI_INTEL_MON_DAMAGE_MASK) > (dst->flags & AI_INTEL_MON_DAMAGE_MASK))
            dst->flags = (dst->flags & ~AI_INTEL_MON_DAMAGE_MASK) | (obs->flags & AI_INTEL_MON_DAMAGE_MASK);
    }
    rec->switches = min(rec->switches + gBattleResults.playerSwitchesCounter, 0xFFFF);
    rec->heals = min(rec->heals + gBattleResults.numHealingItemsUsed, 255);
    rec->revives = min(rec->revives + gBattleResults.numRevivesUsed, 255);
    rec->turns = min(rec->turns + gBattleResults.battleTurnCounter, 255);
    rec->led = sObs.led;
    rec->orderMask |= sObs.orderMask;
    for (u32 i = 0; i < sObs.habitUsed; i++)
    {
        struct AiIntelHabit *cell = NULL;

        for (u32 h = 0; h < AI_INTEL_HABIT_SLOTS; h++)
        {
            if (rec->habits[h].count != 0 && rec->habits[h].key == sObs.habitKeys[i])
            {
                cell = &rec->habits[h];
                break;
            }
        }
        if (cell == NULL)
        {
            for (u32 h = 0; h < AI_INTEL_HABIT_SLOTS; h++)
            {
                if (rec->habits[h].count == 0)
                {
                    cell = &rec->habits[h];
                    cell->key = sObs.habitKeys[i];
                    break;
                }
            }
        }
        if (cell == NULL)
            break; // table full: drop the rest rather than evict a habit
        cell->count = min(cell->count + sObs.habitCounts[i], 255);
    }
    rec->seen = 0;
    for (u32 m = 0; m < PARTY_SIZE; m++)
    {
        if (rec->mons[m].species != SPECIES_NONE)
            rec->seen++;
    }
    rec->confidence = AI_INTEL_CONFIDENCE_MAX;
    rec->reportedAtBattle = save->battles;
    rec->decay = 0;
    if (gSaveBlock1Ptr != NULL)
    {
        rec->lastMapGroup = gSaveBlock1Ptr->location.mapGroup;
        rec->lastMapNum = gSaveBlock1Ptr->location.mapNum;
    }
    save->active = (u8)(rec - save->groups);
    FixGroupChecksum(rec);
}

// -------------------------------------------------------------------------
// lifecycle

void AiIntel_BattleBegin(void)
{
    struct AiIntelSave *save = Save();

    memset(&sObs, 0, sizeof(sObs));
    if (!IsTrainerBattle())
        return;
    if (save->magic != AI_INTEL_SAVE_MAGIC)
    {
        memset(save, 0, sizeof(*save));
        save->magic = AI_INTEL_SAVE_MAGIC;
        save->version = AI_INTEL_RECORD_VERSION;
    }

    // Every trainer battle advances the clock the decay is measured on,
    // and leaving a chain's maps clears AI_INTEL_GROUP_INTACT on its record.
    if (save->battles < 0xFFFF)
        save->battles++;
    for (u32 i = 0; i < AI_INTEL_SAVED_GROUPS; i++)
    {
        struct AiIntelGroup *rec = &save->groups[i];

        if (rec->magic != AI_INTEL_GROUP_MAGIC)
            continue;
        if (!GroupIsValid(rec))
        {
            memset(rec, 0, sizeof(*rec));
            continue;
        }
        if ((rec->flags & AI_INTEL_GROUP_INTACT) && !MapBelongsToGroup(rec->group))
        {
            rec->flags &= ~AI_INTEL_GROUP_INTACT;
            FixGroupChecksum(rec);
        }
    }

    sObs.group = AiIntel_TrainerGroup(TRAINER_BATTLE_PARAM.opponentA);
    sObs.role = AiIntel_TrainerRole(TRAINER_BATTLE_PARAM.opponentA);
#if TESTING
    if (sTestGroup != 0)
    {
        sObs.group = sTestGroup;
        sObs.role = sTestRole;
    }
#endif
    sObs.active = sObs.group != 0;
}

// AI_DISTILL_INTEL_REPORTING 0 keeps the save layout and every observation
// hook, but never writes a crony's report: the record stays blind. It is the
// control arm for "does the boss change because of what the cronies saw".
static bool32 ReportingEnabled(void)
{
#if !AI_DISTILL_INTEL_REPORTING
    return FALSE;
#elif TESTING
    return sTestNoReport == 0;
#else
    return TRUE;
#endif
}

void AiIntel_BattleEnd(void)
{
    struct AiIntelGroup *rec;

#if TESTING
    sTestGroup = 0;
    sTestRole = 0;
#endif
    if (!sObs.active || sObs.committed)
        return;
    sObs.committed = TRUE;
    if (!(sObs.role & AI_INTEL_ROLE_WRITER) || sObs.count == 0 || !ReportingEnabled())
        return;
    rec = ClaimGroup(sObs.group);
    if (rec == NULL)
        return;
    if (rec->flags & AI_INTEL_GROUP_LOCKED)
        return;
    MergeObsIntoGroup(rec);
}

void AiIntel_ObserveSendOut(u32 battler)
{
    struct AiIntelObsMon *mon;
    u8 slot;

    if (!sObs.active || GetBattlerSide(battler) != B_SIDE_PLAYER)
        return;
    slot = gBattlerPartyIndexes[battler];
    mon = AddObs(slot, gBattleMons[battler].species, gBattleMons[battler].level);
    if (mon == NULL)
        return;
    if ((mon->flags & AI_INTEL_MON_SPEED_MASK) == 0)
        mon->flags |= SpeedTell(battler) << AI_INTEL_MON_SPEED_SHIFT;
    if ((mon->flags & AI_INTEL_MON_DAMAGE_MASK) == 0)
        mon->flags |= DamageBand(battler) << AI_INTEL_MON_DAMAGE_SHIFT;
}

void AiIntel_ObserveMove(u32 battler, u16 move)
{
    struct AiIntelObsMon *mon;

    if (!sObs.active || GetBattlerSide(battler) != B_SIDE_PLAYER || !IsValidIntelMove(move))
        return;
    mon = AddObs(gBattlerPartyIndexes[battler], gBattleMons[battler].species, gBattleMons[battler].level);
    if (mon == NULL)
        return;
    ObserveHabit(battler, ActionClass(move));
    for (u32 i = 0; i < MAX_MON_MOVES; i++)
    {
        if (mon->moves[i] == move)
            return;
    }
    for (u32 i = 0; i < MAX_MON_MOVES; i++)
    {
        if (mon->moves[i] == MOVE_NONE)
        {
            mon->moves[i] = move;
            return;
        }
    }
}

void AiIntel_ObserveAbility(u32 battler, u16 ability)
{
    struct AiIntelObsMon *mon;

    if (!sObs.active || GetBattlerSide(battler) != B_SIDE_PLAYER || ability == ABILITY_NONE)
        return;
    mon = AddObs(gBattlerPartyIndexes[battler], gBattleMons[battler].species, gBattleMons[battler].level);
    if (mon == NULL)
        return;
    mon->ability = ability;
    mon->flags |= AI_INTEL_MON_ABILITY_KNOWN;
}

void AiIntel_ObserveItemEffect(u32 battler, u8 holdEffect)
{
    struct AiIntelObsMon *mon;

    if (!sObs.active || GetBattlerSide(battler) != B_SIDE_PLAYER || holdEffect == HOLD_EFFECT_NONE)
        return;
    mon = AddObs(gBattlerPartyIndexes[battler], gBattleMons[battler].species, gBattleMons[battler].level);
    if (mon == NULL)
        return;
    mon->itemEffect = holdEffect;
    mon->flags |= AI_INTEL_MON_ITEM_KNOWN;
}

void AiIntel_ObserveLeave(u32 battler)
{
    struct AiIntelObsMon *mon;

    if (!sObs.active || GetBattlerSide(battler) != B_SIDE_PLAYER)
        return;
    mon = FindObsBySlot(gBattlerPartyIndexes[battler]);
    if (mon == NULL)
        return;
    if (gBattleMons[battler].hp > 0)
        ObserveHabit(battler, AI_INTEL_ACTION_SWITCH); // it left on purpose, not by fainting
    {
        u8 band = DamageBand(battler) << AI_INTEL_MON_DAMAGE_SHIFT;

        if ((mon->flags & AI_INTEL_MON_DAMAGE_MASK) < band)
            mon->flags = (mon->flags & ~AI_INTEL_MON_DAMAGE_MASK) | band;
    }
}

// -------------------------------------------------------------------------
// read side

static const struct AiIntelMon *FindReportedMon(u16 species)
{
    struct AiIntelGroup *rec;

    if (!sObs.active || !(sObs.role & AI_INTEL_ROLE_READER))
        return NULL;
    if (!IsValidIntelSpecies(species))
        return NULL;
    rec = FindGroup(sObs.group);
    if (rec == NULL || !GroupIsValid(rec))
        return NULL;
    if (DecayedConfidence(rec) == 0)
        return NULL;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if (rec->mons[i].species == species)
            return &rec->mons[i];
    }
    return NULL;
}

bool32 AiIntel_KnowsMove(u32 battler, u16 move)
{
#if AI_INTEL_TRUST_MOVES
    const struct AiIntelMon *mon;
    u32 side = GetBattlerSide(battler);

    if (side != B_SIDE_PLAYER)
        return FALSE;
    mon = FindReportedMon(gBattleMons[battler].species);
    if (mon == NULL)
        return FALSE;
    for (u32 i = 0; i < MAX_MON_MOVES; i++)
    {
        if (mon->moves[i] == move)
            return TRUE;
    }
#else
    (void)battler;
    (void)move;
#endif
    return FALSE;
}

void AiIntel_ApplyToBattler(u32 battler)
{
#if AI_INTEL_TRUST_MOVES
    struct AiPartyMon *aiMon;
    const struct AiIntelMon *mon;

    if (GetBattlerSide(battler) != B_SIDE_PLAYER)
        return;
    mon = FindReportedMon(gBattleMons[battler].species);
    if (mon == NULL)
        return;
    aiMon = GetRecordedPartyMonData(battler);
    for (u32 i = 0; i < MAX_MON_MOVES; i++)
    {
        if (aiMon->moves[i] == MOVE_NONE && IsValidIntelMove(mon->moves[i]))
            aiMon->moves[i] = mon->moves[i];
    }
    if (aiMon->ability == ABILITY_NONE && (mon->flags & AI_INTEL_MON_ABILITY_KNOWN) && mon->ability < ABILITIES_COUNT)
        aiMon->ability = mon->ability;
    if (aiMon->holdEffect == HOLD_EFFECT_NONE && (mon->flags & AI_INTEL_MON_ITEM_KNOWN))
        aiMon->holdEffect = mon->itemEffect;
    // The lead is copied into the AI's knowledge before the switch-in path
    // runs, so mirror it here as well.
    if (gBattleHistory != NULL)
    {
        for (u32 i = 0; i < MAX_MON_MOVES; i++)
        {
            if (gBattleHistory->usedMoves[battler][i] == MOVE_NONE && aiMon->moves[i] != MOVE_NONE)
                gBattleHistory->usedMoves[battler][i] = aiMon->moves[i];
        }
        if (gBattleHistory->abilities[battler] == ABILITY_NONE && aiMon->ability != ABILITY_NONE)
            gBattleHistory->abilities[battler] = aiMon->ability;
        if (gBattleHistory->itemEffects[battler] == HOLD_EFFECT_NONE && aiMon->holdEffect != HOLD_EFFECT_NONE)
            gBattleHistory->itemEffects[battler] = aiMon->holdEffect;
    }
#else
    (void)battler;
#endif
}

// -------------------------------------------------------------------------
// record access

struct AiIntelSave *AiIntel_GetSave(void)
{
    return Save();
}

u8 AiIntel_TrainerGroup(u16 trainerId)
{
#if AI_DISTILL_INTEL
    for (u32 i = 0; i < AI_INTEL_GROUP_MEMBER_COUNT; i++)
    {
        if (sAiIntelGroups[i].trainerId == trainerId)
            return sAiIntelGroups[i].group;
    }
#else
    (void)trainerId;
#endif
    return 0;
}

u8 AiIntel_TrainerRole(u16 trainerId)
{
#if AI_DISTILL_INTEL
    for (u32 i = 0; i < AI_INTEL_GROUP_MEMBER_COUNT; i++)
    {
        if (sAiIntelGroups[i].trainerId == trainerId)
            return sAiIntelGroups[i].role;
    }
#else
    (void)trainerId;
#endif
    return AI_INTEL_ROLE_NONE;
}

static struct AiIntelGroup *ActiveGroup(void)
{
    struct AiIntelGroup *rec;
    u8 group = 0;

    if (sObs.active && !sObs.committed)
        group = sObs.group;
    if (group == 0)
        group = CurrentMapGroup();
    if (group == 0 && sObs.active)
        group = sObs.group;
    if (group == 0)
        group = AiIntel_TrainerGroup(TRAINER_BATTLE_PARAM.opponentA);
    if (group == 0)
        return NULL;
    rec = FindGroup(group);
    if (rec == NULL || !GroupIsValid(rec))
        return NULL;
    return rec;
}

u8 AiIntel_Confidence(void)
{
    struct AiIntelGroup *rec = ActiveGroup();

    if (rec == NULL)
        return 0;
    return DecayedConfidence(rec);
}

void AiIntel_ResetChain(void)
{
    struct AiIntelGroup *rec = ActiveGroup();

    if (rec == NULL)
        return;
    memset(rec, 0, sizeof(*rec));
    memset(&sObs, 0, sizeof(sObs));
}

void AiIntel_LockChain(void)
{
    struct AiIntelGroup *rec = ActiveGroup();

    if (rec == NULL)
        return;
    rec->flags |= AI_INTEL_GROUP_LOCKED;
    FixGroupChecksum(rec);
}

// -------------------------------------------------------------------------
// orientation classifier

static const u8 *WeightsForEffect(u16 effect)
{
    for (u32 i = 0; i < AI_INTEL_EFFECT_WEIGHT_COUNT; i++)
    {
        if (sAiIntelEffectWeights[i].effect == effect)
            return sAiIntelEffectWeights[i].weights;
    }
    return NULL;
}

static const u8 *WeightsForMove(u16 move)
{
    for (u32 i = 0; i < AI_INTEL_MOVE_WEIGHT_COUNT; i++)
    {
        if (sAiIntelMoveWeights[i].move == move)
            return sAiIntelMoveWeights[i].weights;
    }
    return NULL;
}

static const u8 *WeightsForHoldEffect(u8 holdEffect)
{
    for (u32 i = 0; i < AI_INTEL_HOLD_EFFECT_WEIGHT_COUNT; i++)
    {
        if (sAiIntelHoldEffectWeights[i].holdEffect == holdEffect)
            return sAiIntelHoldEffectWeights[i].weights;
    }
    return NULL;
}

static const u8 *WeightsForAbility(u16 ability)
{
    for (u32 i = 0; i < AI_INTEL_ABILITY_WEIGHT_COUNT; i++)
    {
        if (sAiIntelAbilityWeights[i].ability == ability)
            return sAiIntelAbilityWeights[i].weights;
    }
    return NULL;
}

static void AddWeights(u16 acc[AI_INTEL_ORIENT_COUNT], const u8 *w)
{
    if (w == NULL)
        return;
    for (u32 i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
        acc[i] += w[i];
}

void AiIntel_ClassifyMon(const struct AiIntelMon *mon, u16 referenceLevel, u8 out[AI_INTEL_ORIENT_COUNT])
{
    u16 acc[AI_INTEL_ORIENT_COUNT] = {0};
    u32 total = 0;
    bool32 hasSet = FALSE;

    for (u32 i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
        out[i] = 0;
    if (mon == NULL || !(mon->flags & AI_INTEL_MON_SEEN))
        return;
    // Skip species that do not exist or are disabled in this build config;
    // allow SPECIES_NONE for synthetic move-only classification.
    if (mon->species != SPECIES_NONE && !IsValidIntelSpecies(mon->species))
        return;

    for (u32 i = 0; i < MAX_MON_MOVES; i++)
    {
        u16 move = mon->moves[i];
        const u8 *w;

        if (!IsValidIntelMove(move))
            continue;
        w = WeightsForMove(move);
        if (w == NULL)
        {
            if (GetMoveEffect(move) == EFFECT_STAT_CHANGE)
                w = (GetMoveTarget(move) == TARGET_USER) ? sAiIntelSelfBoostWeights : sAiIntelFoeDropWeights;
            else
                w = WeightsForEffect(GetMoveEffect(move));
        }
        AddWeights(acc, w);
        hasSet = TRUE;
        if (GetMovePower(move) >= AI_INTEL_STRONG_POWER)
            AddWeights(acc, sAiIntelStrongMoveWeights);
    }
    if (mon->flags & AI_INTEL_MON_ITEM_KNOWN)
    {
        AddWeights(acc, WeightsForHoldEffect(mon->itemEffect));
        hasSet = TRUE;
    }
    if (mon->flags & AI_INTEL_MON_ABILITY_KNOWN)
    {
        AddWeights(acc, WeightsForAbility(mon->ability));
        hasSet = TRUE;
    }
    // Level and damage tells only refine a set that has been observed at all;
    // on their own they say nothing about the role.
    if (!hasSet)
        return;
    switch ((mon->flags & AI_INTEL_MON_SPEED_MASK) >> AI_INTEL_MON_SPEED_SHIFT)
    {
    case 1: // it outsped the crony's active mon
        AddWeights(acc, sAiIntelOutspedWeights);
        break;
    default:
        break;
    }
    if (referenceLevel != 0 && mon->level + 2 >= referenceLevel)
        AddWeights(acc, sAiIntelLevelAheadWeights);
    if (((mon->flags & AI_INTEL_MON_DAMAGE_MASK) >> AI_INTEL_MON_DAMAGE_SHIFT) == 1)
        AddWeights(acc, sAiIntelDamageLowWeights);

    for (u32 i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
        total += acc[i];
    if (total == 0)
        return;
    for (u32 i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
    {
        u32 v = acc[i] * 255 / total;

        out[i] = v > 255 ? 255 : v;
    }
}

// -------------------------------------------------------------------------
// script queries

u8 AiIntel_HabitCount(u8 situation, u8 action)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u8 key = AI_INTEL_HABIT_KEY(situation, action);

    if (rec == NULL)
        return 0;
    for (u32 i = 0; i < AI_INTEL_HABIT_SLOTS; i++)
    {
        if (rec->habits[i].count != 0 && rec->habits[i].key == key)
            return rec->habits[i].count;
    }
    return 0;
}

u8 AiIntel_SeenCount(void)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u8 count = 0;

    if (rec == NULL)
        return 0;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if ((rec->mons[i].flags & AI_INTEL_MON_SEEN) && IsValidIntelSpecies(rec->mons[i].species))
            count++;
    }
    return count;
}

u8 AiIntel_CountSeenOfType(u8 type)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u8 count = 0;

    if (rec == NULL || type == TYPE_NONE || type >= NUMBER_OF_MON_TYPES)
        return 0;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        u16 species = rec->mons[i].species;

        if (!(rec->mons[i].flags & AI_INTEL_MON_SEEN) || !IsValidIntelSpecies(species))
            continue;
        if (GetSpeciesType(species, 0) == type || GetSpeciesType(species, 1) == type)
            count++;
    }
    return count;
}

u8 AiIntel_OrientWeightOfBest(u8 orient)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u16 reference = AiIntel_HighestLevelSeen();
    u8 best = 0;

    if (rec == NULL || orient >= AI_INTEL_ORIENT_COUNT)
        return 0;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        u8 weights[AI_INTEL_ORIENT_COUNT];

        if (!IsValidIntelSpecies(rec->mons[i].species))
            continue;
        AiIntel_ClassifyMon(&rec->mons[i], reference, weights);
        if (weights[orient] > best)
            best = weights[orient];
    }
    return best;
}

u16 AiIntel_HighestLevelSeen(void)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u16 best = 0;

    if (rec == NULL)
        return 0;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if (IsValidIntelSpecies(rec->mons[i].species) && rec->mons[i].level > best)
            best = rec->mons[i].level;
    }
    return best;
}

bool32 AiIntel_HasSeenSpecies(u16 species)
{
    struct AiIntelGroup *rec = ActiveGroup();

    if (rec == NULL || !IsValidIntelSpecies(species))
        return FALSE;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if (rec->mons[i].species == species)
            return TRUE;
    }
    return FALSE;
}

bool32 AiIntel_HasSeenMove(u16 move)
{
    struct AiIntelGroup *rec = ActiveGroup();

    if (rec == NULL || !IsValidIntelMove(move))
        return FALSE;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if (!IsValidIntelSpecies(rec->mons[i].species))
            continue;
        for (u32 m = 0; m < MAX_MON_MOVES; m++)
        {
            if (rec->mons[i].moves[m] == move)
                return TRUE;
        }
    }
    return FALSE;
}

#if AI_DISTILL_INTEL_TEXT
bool32 AiIntel_BufferIntroText(void)
{
    struct AiIntelGroup *rec = ActiveGroup();
    u16 species = SPECIES_NONE;
    u16 move = MOVE_NONE;

    if (rec == NULL)
        return FALSE;
    for (u32 i = 0; i < PARTY_SIZE; i++)
    {
        if (IsValidIntelSpecies(rec->mons[i].species))
        {
            species = rec->mons[i].species;
            for (u32 m = 0; m < MAX_MON_MOVES; m++)
            {
                if (IsValidIntelMove(rec->mons[i].moves[m]))
                {
                    move = rec->mons[i].moves[m];
                    break;
                }
            }
            break;
        }
    }
    if (species == SPECIES_NONE)
        return FALSE;
    // gText_BufferIntelSpecies / _Move are authored next to the boss's text.
    StringCopy(gStringVar1, GetSpeciesName(species));
    if (move != MOVE_NONE)
        StringCopy(gStringVar2, GetMoveName(move));
    return TRUE;
}
#endif

#else // !AI_DISTILL_INTEL

void AiIntel_BattleBegin(void) {}
void AiIntel_BattleEnd(void) {}
void AiIntel_ObserveSendOut(u32 battler) { (void)battler; }
void AiIntel_ObserveMove(u32 battler, u16 move) { (void)battler; (void)move; }
void AiIntel_ObserveAbility(u32 battler, u16 ability) { (void)battler; (void)ability; }
void AiIntel_ObserveItemEffect(u32 battler, u8 holdEffect) { (void)battler; (void)holdEffect; }
void AiIntel_ObserveLeave(u32 battler) { (void)battler; }
void AiIntel_ApplyToBattler(u32 battler) { (void)battler; }
bool32 AiIntel_KnowsMove(u32 battler, u16 move) { (void)battler; (void)move; return FALSE; }
struct AiIntelSave *AiIntel_GetSave(void) { return NULL; }
u8 AiIntel_TrainerRole(u16 trainerId) { (void)trainerId; return AI_INTEL_ROLE_NONE; }
u8 AiIntel_TrainerGroup(u16 trainerId) { (void)trainerId; return 0; }
u8 AiIntel_Confidence(void) { return 0; }
void AiIntel_ResetChain(void) {}
void AiIntel_LockChain(void) {}
void AiIntel_ClassifyMon(const struct AiIntelMon *mon, u16 referenceLevel, u8 out[AI_INTEL_ORIENT_COUNT])
{
    u32 i;

    (void)mon;
    (void)referenceLevel;
    for (i = 0; i < AI_INTEL_ORIENT_COUNT; i++)
        out[i] = 0;
}
u8 AiIntel_HabitCount(u8 situation, u8 action) { (void)situation; (void)action; return 0; }
u8 AiIntel_SeenCount(void) { return 0; }
u8 AiIntel_CountSeenOfType(u8 type) { (void)type; return 0; }
u8 AiIntel_OrientWeightOfBest(u8 orient) { (void)orient; return 0; }
u16 AiIntel_HighestLevelSeen(void) { return 0; }
bool32 AiIntel_HasSeenSpecies(u16 species) { (void)species; return FALSE; }
bool32 AiIntel_HasSeenMove(u16 move) { (void)move; return FALSE; }
#if AI_DISTILL_INTEL_TEXT
bool32 AiIntel_BufferIntroText(void) { return FALSE; }
#endif

#endif // AI_DISTILL_INTEL

// -------------------------------------------------------------------------
// test seams

#if TESTING && AI_DISTILL_INTEL
void AiIntel_TestReset(void)
{
    memset(&sObs, 0, sizeof(sObs));
    memset(Save(), 0, sizeof(struct AiIntelSave));
    sTestGroup = 0;
    sTestRole = 0;
    sTestNoReport = 0;
}

void AiIntel_TestSetReporting(bool32 enabled)
{
    sTestNoReport = !enabled;
}

void AiIntel_TestSetRecord(u8 group, const struct AiIntelGroup *rec)
{
    struct AiIntelSave *save = Save();
    struct AiIntelGroup *dst;

    memset(save, 0, sizeof(*save));
    save->magic = AI_INTEL_SAVE_MAGIC;
    save->version = AI_INTEL_RECORD_VERSION;
    save->used = 1;
    dst = &save->groups[0];
    *dst = *rec;
    dst->magic = AI_INTEL_GROUP_MAGIC;
    dst->group = group;
    dst->version = AI_INTEL_RECORD_VERSION;
    FixGroupChecksum(dst);
    AiIntel_TestSetActive(group, AI_INTEL_ROLE_READER);
}

void AiIntel_TestSetActive(u8 group, u8 role)
{
    memset(&sObs, 0, sizeof(sObs));
    sObs.active = TRUE;
    sObs.group = group;
    sObs.role = role;
}

void AiIntel_TestSetGroup(u8 group, u8 role)
{
    sTestGroup = group;
    sTestRole = role;
}
#endif // TESTING && AI_DISTILL_INTEL

// -------------------------------------------------------------------------
// script specials (always present so authored scripts link either way)

void AiIntelResetChain(void)
{
    AiIntel_ResetChain();
    gSpecialVar_Result = TRUE;
}

void AiIntelLockChain(void)
{
    AiIntel_LockChain();
    gSpecialVar_Result = TRUE;
}

void AiIntelGetSeenCount(void)
{
    gSpecialVar_Result = AiIntel_SeenCount();
}

void AiIntelCountSeenOfType(void)
{
    gSpecialVar_Result = AiIntel_CountSeenOfType(gSpecialVar_0x8004);
}

void AiIntelGetOrientationWeight(void)
{
    gSpecialVar_Result = AiIntel_OrientWeightOfBest(gSpecialVar_0x8004);
}

void AiIntelGetHighestLevel(void)
{
    gSpecialVar_Result = AiIntel_HighestLevelSeen();
}

void AiIntelHasSeenSpecies(void)
{
    gSpecialVar_Result = AiIntel_HasSeenSpecies(gSpecialVar_0x8004);
}

void AiIntelHasSeenMove(void)
{
    gSpecialVar_Result = AiIntel_HasSeenMove(gSpecialVar_0x8004);
}

void AiIntelGetConfidence(void)
{
    gSpecialVar_Result = AiIntel_Confidence();
}

void AiIntelGetHabitCount(void)
{
    gSpecialVar_Result = AiIntel_HabitCount(gSpecialVar_0x8004, gSpecialVar_0x8005);
}

void AiIntelBufferIntroText(void)
{
#if AI_DISTILL_INTEL_TEXT
    gSpecialVar_Result = AiIntel_BufferIntroText();
#else
    gSpecialVar_Result = FALSE;
#endif
}
