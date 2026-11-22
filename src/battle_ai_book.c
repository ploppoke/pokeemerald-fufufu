#include "global.h"
#include "battle_ai_book.h"

// Offline opening-book and hand-plan runtime reader.
// Compiled out when AI_DISTILL_BOOK == 0 so stock builds have zero ROM impact
// and every lookup falls back cleanly to the ordinary AI search.

#if AI_DISTILL_BOOK

#if IS_FRLG
#include "data/ai_book_data_frlg.inc"
#else
#include "data/ai_book_data.inc"
#endif

_Static_assert(AI_BOOK_DATA_FORMAT_VERSION == 1u,
               "ai_book_data.inc format version mismatch");
_Static_assert(AI_BOOK_DATA_GEN_TAG == AI_BOOK_EXPECTED_GEN_TAG,
               "ai_book_data.inc is stale for current config; regenerate with tools/ai-distill/book/make_book.py");
_Static_assert(sizeof(sAiBookTrainerIds) == (AI_BOOK_DATA_TRAINER_COUNT ? AI_BOOK_DATA_TRAINER_COUNT * sizeof(u16) : sizeof(u16)),
               "sAiBookTrainerIds size mismatch");
_Static_assert(sizeof(sAiBookTrainerRecords) == (AI_BOOK_DATA_TRAINER_COUNT ? AI_BOOK_DATA_TRAINER_COUNT * AI_BOOK_RECORD_STRIDE : 1u),
               "sAiBookTrainerRecords size mismatch");

#if TESTING
EWRAM_DATA static u16 sTestForceOffTrainerId = 0;

void AiBook_TestSetForceOff(u16 trainerId)
{
    sTestForceOffTrainerId = trainerId;
}
#endif

static u32 FnvUpdateByte(u32 h, u8 b)
{
    h ^= b;
    return h * 0x01000193u;
}

static u32 FnvUpdateU16(u32 h, u16 v)
{
    h = FnvUpdateByte(h, (u8)(v & 0xFFu));
    return FnvUpdateByte(h, (u8)((v >> 8) & 0xFFu));
}

static u32 FnvUpdateU32(u32 h, u32 v)
{
    h = FnvUpdateU16(h, (u16)(v & 0xFFFFu));
    return FnvUpdateU16(h, (u16)((v >> 16) & 0xFFFFu));
}

static u16 ReadU16LE(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

u16 AiBook_HashTrainer(const struct Trainer *trainer)
{
    u32 h = 0x811C9DC5u;
    u8 isDoubles;

    if (trainer == NULL)
        return 0;

    isDoubles = (trainer->battleType == TRAINER_BATTLE_TYPE_DOUBLES) ? 1u : 0u;
    h = FnvUpdateU32(h, AI_BOOK_EXPECTED_GEN_TAG);
    h = FnvUpdateByte(h, trainer->partySize);
    h = FnvUpdateByte(h, isDoubles);

    for (u32 i = 0; i < trainer->partySize; i++)
    {
        const struct TrainerMon *mon = &trainer->party[i];
        u8 gflags = (u8)((mon->shouldUseDynamax ? 1u : 0u) | ((mon->gigantamaxFactor ? 1u : 0u) << 1));

        h = FnvUpdateU16(h, (u16)mon->species);
        h = FnvUpdateByte(h, mon->lvl);
        h = FnvUpdateU16(h, (u16)mon->heldItem);
        h = FnvUpdateU16(h, (u16)mon->ability);
        for (u32 m = 0; m < MAX_MON_MOVES; m++)
            h = FnvUpdateU16(h, (u16)mon->moves[m]);
        h = FnvUpdateByte(h, (u8)mon->teraType);
        h = FnvUpdateByte(h, gflags);
    }

    return (u16)((h ^ (h >> 16)) & 0xFFFFu);
}

s32 AiBook_FindIndex(u16 trainerId)
{
    s32 lo = 0;
    s32 hi = (s32)AI_BOOK_DATA_TRAINER_COUNT - 1;

    while (lo <= hi)
    {
        s32 mid = lo + ((hi - lo) >> 1);
        u16 cur = sAiBookTrainerIds[mid];

        if (cur == trainerId)
            return mid;
        if (cur < trainerId)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return -1;
}

static const u8 *ValidatedRecord(u16 trainerId, const struct Trainer *trainer)
{
    s32 idx;
    const u8 *rec;
    u8 flags;
    u16 expectedHash;

    if (trainer == NULL)
        return NULL;
    idx = AiBook_FindIndex(trainerId);
    if (idx < 0)
        return NULL;

    rec = &sAiBookTrainerRecords[(u32)idx * AI_BOOK_RECORD_STRIDE];
    flags = rec[7];
    if (flags & AI_BOOK_FLAG_OFF)
        return NULL;
#if TESTING
    if (sTestForceOffTrainerId != 0 && sTestForceOffTrainerId == trainerId)
        return NULL;
#endif
    expectedHash = ReadU16LE(&rec[0]);
    if (expectedHash != AiBook_HashTrainer(trainer))
        return NULL;
    return rec;
}

bool32 AiBook_LookupHandPlan(u16 trainerId, const struct Trainer *trainer, struct AiBookHandPlan *out)
{
    const u8 *rec = ValidatedRecord(trainerId, trainer);
    const u8 *p;
    u16 planOffset;
    u8 hdr0;

    if (rec == NULL || out == NULL)
        return FALSE;

    planOffset = ReadU16LE(&rec[2]);
    if (planOffset == 0xFFFFu || planOffset >= AI_BOOK_BYTES_PLANS)
        return FALSE;

    memset(out, 0, sizeof(*out));
    p = &sAiBookPlans[planOffset];
    hdr0 = p[0];
    out->flags = rec[7];
    out->partySize = hdr0 & 7u;
    out->pace = (hdr0 >> 3) & 1u;
    out->isFull = (hdr0 >> 7) & 1u;

    if (!out->isFull)
    {
        u8 b1 = p[1];
        u8 b2 = p[2];

        out->leadPrefSlot = (hdr0 >> 4) & 7u;
        out->teamOrientPrimary = b1 & 7u;
        out->teamOrientSecondary = (b1 >> 3) & 7u;
        out->teamOrientShareQ = (b1 >> 6) & 3u;
        out->teamGimmickTiming = b2 & 3u;
        out->teamGimmickKind = (b2 >> 2) & 7u;
        out->leadPrefReason = (b2 >> 5) & 7u;
        return TRUE;
    }

    // Full plan: 2 B header (+ 2 B leadTableIdx if HAS_LEAD_TABLE) + 3 B/mon
    {
        u8 hdr1 = p[1];
        const u8 *cur = p + 2;
        u32 n = out->partySize > PARTY_SIZE ? PARTY_SIZE : out->partySize;

        out->aceSlot = (hdr0 >> 4) & 7u;
        out->leadPrefSlot = hdr1 & 7u;
        out->firstSacSlot = (hdr1 >> 3) & 7u;
        if (out->flags & AI_BOOK_FLAG_HAS_LEAD_TABLE)
            cur += 2;

        for (u32 i = 0; i < n; i++)
        {
            u8 b0 = cur[0];
            u8 b1 = cur[1];
            u8 b2 = cur[2];

            out->mons[i].orientPrimary = b0 & 7u;
            out->mons[i].orientSecondary = (b0 >> 3) & 7u;
            out->mons[i].orientShareQ = (b0 >> 6) & 3u;
            out->mons[i].threatMask = b1 & 0xFu;
            out->mons[i].commitRank = (b1 >> 4) & 7u;
            out->mons[i].isSacrifice = (b1 >> 7) & 1u;
            out->mons[i].gimmickTiming = b2 & 3u;
            out->mons[i].gimmickKind = (b2 >> 2) & 7u;
            out->mons[i].isAce = (b2 >> 5) & 1u;
            cur += 3;
        }
        if (n > 0)
        {
            u32 lead = out->leadPrefSlot < n ? out->leadPrefSlot : 0;

            out->teamOrientPrimary = out->mons[lead].orientPrimary;
            out->teamOrientSecondary = out->mons[lead].orientSecondary;
            out->teamOrientShareQ = out->mons[lead].orientShareQ;
        }
    }
    return TRUE;
}

bool32 AiBook_GetLeadTable(u16 trainerId, const struct Trainer *trainer, u16 outSpecies[AI_BOOK_EXACT_LEADS])
{
    const u8 *rec = ValidatedRecord(trainerId, trainer);
    u16 planOffset;
    u16 leadTableIdx;
    const u8 *p;

    if (rec == NULL || outSpecies == NULL)
        return FALSE;
    if (!(rec[7] & AI_BOOK_FLAG_HAS_LEAD_TABLE))
        return FALSE;

    planOffset = ReadU16LE(&rec[2]);
    if (planOffset == 0xFFFFu || (u32)planOffset + 4u > AI_BOOK_BYTES_PLANS)
        return FALSE;

    p = &sAiBookPlans[planOffset];
    if (!(p[0] & 0x80u)) // leadTableIdx is stored only in full plans
        return FALSE;
    leadTableIdx = ReadU16LE(&p[2]);
    if (leadTableIdx >= AI_BOOK_DATA_LEAD_TABLE_COUNT)
        return FALSE;

    for (u32 i = 0; i < AI_BOOK_EXACT_LEADS; i++)
        outSpecies[i] = sAiBookLeadTables[(u32)leadTableIdx * AI_BOOK_EXACT_LEADS + i];
    return TRUE;
}

bool32 AiBook_LookupDecision(u16 trainerId, const struct Trainer *trainer, u16 localKey, struct AiBookDecision *out)
{
    const u8 *rec = ValidatedRecord(trainerId, trainer);
    u8 entryCount;

    (void)localKey;
    (void)out;
    if (rec == NULL)
        return FALSE;
    // Refuse unverified or absent decision entries: fall back to ordinary search.
    if (!(rec[7] & AI_BOOK_FLAG_VERIFIED))
        return FALSE;
    entryCount = rec[6];
    if (entryCount == 0 || AI_BOOK_DATA_VERIFIED_ENTRIES == 0u)
        return FALSE;
    // Online-verified delta-coded stream decoder hooks in once arena verification lands.
    (void)sAiBookPayloads;
    (void)sAiBookEntries;
    return FALSE;
}

u32 AiBook_TrainerCount(void)
{
    return AI_BOOK_DATA_TRAINER_COUNT;
}

u32 AiBook_VerifiedEntryCount(void)
{
    return AI_BOOK_DATA_VERIFIED_ENTRIES;
}

u16 AiBook_TrainerIdAt(u32 index)
{
    if (index >= AI_BOOK_DATA_TRAINER_COUNT)
        return 0;
    return sAiBookTrainerIds[index];
}

u16 AiBook_RecordPartyHashAt(u32 index)
{
    if (index >= AI_BOOK_DATA_TRAINER_COUNT)
        return 0;
    return ReadU16LE(&sAiBookTrainerRecords[index * AI_BOOK_RECORD_STRIDE]);
}

u8 AiBook_RecordFlagsAt(u32 index)
{
    if (index >= AI_BOOK_DATA_TRAINER_COUNT)
        return 0;
    return sAiBookTrainerRecords[index * AI_BOOK_RECORD_STRIDE + 7];
}

#else // !AI_DISTILL_BOOK

u16 AiBook_HashTrainer(const struct Trainer *trainer) { (void)trainer; return 0; }
s32 AiBook_FindIndex(u16 trainerId) { (void)trainerId; return -1; }
bool32 AiBook_LookupHandPlan(u16 trainerId, const struct Trainer *trainer, struct AiBookHandPlan *out)
{
    (void)trainerId;
    (void)trainer;
    (void)out;
    return FALSE;
}
bool32 AiBook_GetLeadTable(u16 trainerId, const struct Trainer *trainer, u16 outSpecies[AI_BOOK_EXACT_LEADS])
{
    (void)trainerId;
    (void)trainer;
    (void)outSpecies;
    return FALSE;
}
bool32 AiBook_LookupDecision(u16 trainerId, const struct Trainer *trainer, u16 localKey, struct AiBookDecision *out)
{
    (void)trainerId;
    (void)trainer;
    (void)localKey;
    (void)out;
    return FALSE;
}
u32 AiBook_TrainerCount(void) { return 0; }
u32 AiBook_VerifiedEntryCount(void) { return 0; }
u16 AiBook_TrainerIdAt(u32 index) { (void)index; return 0; }
u16 AiBook_RecordPartyHashAt(u32 index) { (void)index; return 0; }
u8 AiBook_RecordFlagsAt(u32 index) { (void)index; return 0; }

#endif // AI_DISTILL_BOOK
