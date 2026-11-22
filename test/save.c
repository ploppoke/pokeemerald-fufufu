#include "global.h"
#include "ai_intel.h"
#include "pokemon_storage_system.h"
#include "test/test.h"

// If you would like to ensure save compatibility, update the values below with those for your hack. You can find these through the debug menu.
// Please note that this simple check is not 100% foolproof, but should be able to catch most unintended shifts.
#if IS_FRLG
#define T_SAVEBLOCK1_SIZE 15756
#else
#define T_SAVEBLOCK1_SIZE 15568
#endif
#define T_SAVEBLOCK2_SIZE 3884
#define T_SAVEBLOCK3_SIZE 4
#define T_POKEMONSTORAGE_SIZE 34144

TEST("SaveBlock1 is backwards compatible")
{
#if AI_DISTILL_INTEL
    // Intel and Trainer Hill share save space: FREE_TRAINER_HILL frees
    // trainerHillTimes (NUM_TRAINER_HILL_MODES * 4) and TrainerHillSave (12),
    // and the intel record takes its place. Builds with intel off must not move.
    EXPECT_EQ(sizeof(struct SaveBlock1),
              T_SAVEBLOCK1_SIZE - AI_INTEL_HILL_BYTES - (IS_FRLG ? AI_INTEL_TOWER_BYTES : 0) + (int)sizeof(struct AiIntelSave));
#else
    EXPECT_EQ(sizeof(struct SaveBlock1), T_SAVEBLOCK1_SIZE);
#endif
}

TEST("SaveBlock2 is backwards compatible")
{
    EXPECT_EQ(sizeof(struct SaveBlock2), T_SAVEBLOCK2_SIZE);
}

TEST("SaveBlock3 is backwards compatible")
{
    EXPECT_EQ(sizeof(struct SaveBlock3), T_SAVEBLOCK3_SIZE);
}

TEST("PokemonStorage is backwards compatible")
{
    EXPECT_EQ(sizeof(struct PokemonStorage), T_POKEMONSTORAGE_SIZE);
}

#undef T_SAVEBLOCK1_SIZE
#undef T_SAVEBLOCK2_SIZE
#undef T_SAVEBLOCK3_SIZE
#undef T_POKEMONSTORAGE_SIZE
