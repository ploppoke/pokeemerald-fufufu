// Trained Pokefish value model. Generated offline; do not edit by hand.
#ifndef GUARD_AI_DISTILL_MODEL_H
#define GUARD_AI_DISTILL_MODEL_H

#define AI_DISTILL_NUM_FEATURES 16
#define AI_DISTILL_MODEL_VERSION 2

// Weights in Q8; value = dot(features, weights) >> 8.
static const s16 gAiDistillWeights[AI_DISTILL_NUM_FEATURES] =
{
        95,   // my team coverage & answer survivability
      -104,   // their team coverage & unanswered threats (negated)
        72,   // alive & answer count differential
       164,   // expected KO & threshold conversion
       130,   // damage fraction dealt (accuracy/immunity adjusted)
      -116,   // expected retaliation fraction taken (negated)
        46,   // speed advantage & turn-order tempo
        52,   // my sweep paths across remaining foe team
       -56,   // their sweep paths across my remaining team (negated)
        44,   // own setup / stat boost value
        42,   // status, disruption & foe stat drop value
        64,   // healing, recovery & residual balance
        56,   // learned move-effect table value
        31,   // orientation & answer preservation
        36,   // hazards, field control & one-time gimmick asset
        49,   // switch cost & entry matchup delta
};

// Value per move effect (enum BattleMoveEffects). Learned; indexed by the
// engine's own effect enum so new moves inherit their effect's value.
#define AI_DISTILL_EFFECT_COUNT 281
static const s8 gAiDistillEffectValue[AI_DISTILL_EFFECT_COUNT] =
{
       0, // [  0] EFFECT_PLACEHOLDER
       0, // [  1] EFFECT_HIT
      23, // [  2] EFFECT_STAT_CHANGE
     -12, // [  3] EFFECT_DEFENSE_CURL
       0, // [  4] EFFECT_MINIMIZE
      15, // [  5] EFFECT_AUTOTOMIZE
      12, // [  6] EFFECT_NON_VOLATILE_STATUS
       5, // [  7] EFFECT_TERRAIN_BOOST
     -62, // [  8] EFFECT_DREAM_EATER
      -7, // [  9] EFFECT_MIRROR_MOVE
     -33, // [ 10] EFFECT_HAZE
     -13, // [ 11] EFFECT_BIDE
      -4, // [ 12] EFFECT_ROAR
      -4, // [ 13] EFFECT_CONVERSION
      20, // [ 14] EFFECT_RESTORE_HP
      15, // [ 15] EFFECT_LIGHT_SCREEN
      10, // [ 16] EFFECT_REST
     -28, // [ 17] EFFECT_OHKO
       5, // [ 18] EFFECT_FUSION_COMBO
      20, // [ 19] EFFECT_FIXED_PERCENT_DAMAGE
       1, // [ 20] EFFECT_FIXED_HP_DAMAGE
      -5, // [ 21] EFFECT_HEAL_BLOCK
      13, // [ 22] EFFECT_RECOIL_IF_MISS
     -30, // [ 23] EFFECT_MIST
     -28, // [ 24] EFFECT_FOCUS_ENERGY
      -4, // [ 25] EFFECT_CONFUSE
       0, // [ 26] EFFECT_TRANSFORM
      13, // [ 27] EFFECT_REFLECT
       2, // [ 28] EFFECT_TWO_TURNS_ATTACK
       9, // [ 29] EFFECT_SUBSTITUTE
     -29, // [ 30] EFFECT_MIMIC
     -25, // [ 31] EFFECT_METRONOME
      24, // [ 32] EFFECT_LEECH_SEED
     -65, // [ 33] EFFECT_DO_NOTHING
     -65, // [ 34] EFFECT_HOLD_HANDS
     -65, // [ 35] EFFECT_CELEBRATE
     -60, // [ 36] EFFECT_HAPPY_HOUR
     -15, // [ 37] EFFECT_DISABLE
      24, // [ 38] EFFECT_LEVEL_DAMAGE
      22, // [ 39] EFFECT_PSYWAVE
     -19, // [ 40] EFFECT_REFLECT_DAMAGE
      -8, // [ 41] EFFECT_ENCORE
      -1, // [ 42] EFFECT_PAIN_SPLIT
     -59, // [ 43] EFFECT_SNORE
      -6, // [ 44] EFFECT_CONVERSION_2
     -18, // [ 45] EFFECT_LOCK_ON
       0, // [ 46] EFFECT_SKETCH
     -42, // [ 47] EFFECT_SLEEP_TALK
      -8, // [ 48] EFFECT_DESTINY_BOND
      -7, // [ 49] EFFECT_FLAIL
     -29, // [ 50] EFFECT_SPITE
     -13, // [ 51] EFFECT_FALSE_SWIPE
     -12, // [ 52] EFFECT_HEAL_BELL
      36, // [ 53] EFFECT_TRIPLE_KICK
     -30, // [ 54] EFFECT_MEAN_LOOK
      -9, // [ 55] EFFECT_NIGHTMARE
      11, // [ 56] EFFECT_CURSE
     -43, // [ 57] EFFECT_HEALING_WISH
     -25, // [ 58] EFFECT_LUNAR_DANCE
       3, // [ 59] EFFECT_PROTECT
      33, // [ 60] EFFECT_SPIKES
     -31, // [ 61] EFFECT_FORESIGHT
     -12, // [ 62] EFFECT_PERISH_SONG
     -44, // [ 63] EFFECT_ENDURE
       1, // [ 64] EFFECT_ROLLOUT
      -3, // [ 65] EFFECT_SWAGGER
      -7, // [ 66] EFFECT_FURY_CUTTER
     -32, // [ 67] EFFECT_ATTRACT
     -18, // [ 68] EFFECT_RETURN
     -12, // [ 69] EFFECT_PRESENT
       9, // [ 70] EFFECT_FRUSTRATION
     -15, // [ 71] EFFECT_SAFEGUARD
      13, // [ 72] EFFECT_MAGNITUDE
      -6, // [ 73] EFFECT_BATON_PASS
      -3, // [ 74] EFFECT_PURSUIT
     -44, // [ 75] EFFECT_CAPTIVATE
       7, // [ 76] EFFECT_MORNING_SUN
      23, // [ 77] EFFECT_SYNTHESIS
      11, // [ 78] EFFECT_MOONLIGHT
      -4, // [ 79] EFFECT_HIDDEN_POWER
     -22, // [ 80] EFFECT_WEATHER
      23, // [ 81] EFFECT_FELL_STINGER
       0, // [ 82] EFFECT_STAT_CHANGE_HALF_HP
       5, // [ 83] EFFECT_BELLY_DRUM
     -43, // [ 84] EFFECT_PSYCH_UP
      12, // [ 85] EFFECT_EARTHQUAKE
      16, // [ 86] EFFECT_FUTURE_SIGHT
      -8, // [ 87] EFFECT_SOLAR_BEAM
     -43, // [ 88] EFFECT_TELEPORT
     -22, // [ 89] EFFECT_BEAT_UP
      16, // [ 90] EFFECT_SEMI_INVULNERABLE
      25, // [ 91] EFFECT_SOFTBOILED
       7, // [ 92] EFFECT_FIRST_TURN_ONLY
       3, // [ 93] EFFECT_STOCKPILE
     -29, // [ 94] EFFECT_SPIT_UP
     -11, // [ 95] EFFECT_SWALLOW
     -26, // [ 96] EFFECT_OVERWRITE_ABILITY
     -26, // [ 97] EFFECT_TORMENT
     -50, // [ 98] EFFECT_MEMENTO
      18, // [ 99] EFFECT_FACADE
     -22, // [100] EFFECT_FOCUS_PUNCH
      24, // [101] EFFECT_DOUBLE_POWER_ON_ARG_STATUS
     -50, // [102] EFFECT_FOLLOW_ME
     -10, // [103] EFFECT_NATURE_POWER
      -7, // [104] EFFECT_CHARGE
      14, // [105] EFFECT_TAUNT
     -42, // [106] EFFECT_HELPING_HAND
      -8, // [107] EFFECT_TRICK
     -22, // [108] EFFECT_ROLE_PLAY
      21, // [109] EFFECT_WISH
     -12, // [110] EFFECT_ASSIST
     -15, // [111] EFFECT_INGRAIN
     -31, // [112] EFFECT_MAGIC_COAT
     -32, // [113] EFFECT_RECYCLE
       1, // [114] EFFECT_REVENGE
      18, // [115] EFFECT_YAWN
      43, // [116] EFFECT_KNOCK_OFF
       0, // [117] EFFECT_STEAL_ITEM
      20, // [118] EFFECT_ENDEAVOR
       6, // [119] EFFECT_POWER_BASED_ON_USER_HP
     -26, // [120] EFFECT_SKILL_SWAP
     -23, // [121] EFFECT_IMPRISON
      13, // [122] EFFECT_REFRESH
      -1, // [123] EFFECT_GRUDGE
     -20, // [124] EFFECT_SNATCH
      -3, // [125] EFFECT_LOW_KICK
      23, // [126] EFFECT_HIT_ESCAPE
     -39, // [127] EFFECT_MUD_SPORT
     -12, // [128] EFFECT_WEATHER_BALL
     -45, // [129] EFFECT_WATER_SPORT
     -23, // [130] EFFECT_CAMOUFLAGE
      14, // [131] EFFECT_PLEDGE
     -22, // [132] EFFECT_FLING
     -28, // [133] EFFECT_NATURAL_GIFT
       1, // [134] EFFECT_POWER_BASED_ON_TARGET_HP
       9, // [135] EFFECT_ASSURANCE
      -2, // [136] EFFECT_TRUMP_CARD
      21, // [137] EFFECT_ACROBATICS
      11, // [138] EFFECT_HEAT_CRASH
       9, // [139] EFFECT_PUNISHMENT
     -19, // [140] EFFECT_STORED_POWER
       1, // [141] EFFECT_ELECTRO_BALL
     -13, // [142] EFFECT_GYRO_BALL
     -17, // [143] EFFECT_ECHOED_VOICE
       9, // [144] EFFECT_PAYBACK
      -6, // [145] EFFECT_ROUND
       6, // [146] EFFECT_BRINE
       8, // [147] EFFECT_RETALIATE
      30, // [148] EFFECT_FOUL_PLAY
      23, // [149] EFFECT_PSYSHOCK
      15, // [150] EFFECT_ROOST
     -15, // [151] EFFECT_GRAVITY
      -9, // [152] EFFECT_MIRACLE_EYE
      15, // [153] EFFECT_TAILWIND
      -6, // [154] EFFECT_EMBARGO
     -31, // [155] EFFECT_AQUA_RING
      12, // [156] EFFECT_TRICK_ROOM
     -12, // [157] EFFECT_WONDER_ROOM
     -25, // [158] EFFECT_MAGIC_ROOM
     -12, // [159] EFFECT_MAGNET_RISE
      20, // [160] EFFECT_TOXIC_SPIKES
       3, // [161] EFFECT_GASTRO_ACID
      23, // [162] EFFECT_STEALTH_ROCK
      -3, // [163] EFFECT_TELEKINESIS
      -5, // [164] EFFECT_POWER_SWAP
     -16, // [165] EFFECT_GUARD_SWAP
       0, // [166] EFFECT_HEART_SWAP
      -6, // [167] EFFECT_POWER_SPLIT
      -9, // [168] EFFECT_GUARD_SPLIT
      24, // [169] EFFECT_STICKY_WEB
      -1, // [170] EFFECT_LUCKY_CHANT
      30, // [171] EFFECT_SUCKER_PUNCH
     -25, // [172] EFFECT_ENTRAINMENT
     -18, // [173] EFFECT_HEAL_PULSE
      -6, // [174] EFFECT_QUASH
      -6, // [175] EFFECT_ION_DELUGE
       4, // [176] EFFECT_SUPER_EFFECTIVE_ON_ARG
       0, // [177] EFFECT_TOPSY_TURVY
     -23, // [178] EFFECT_TERRAIN
       2, // [179] EFFECT_TWO_TYPED_MOVE
     -17, // [180] EFFECT_ME_FIRST
       0, // [181] EFFECT_ELECTRIFY
      -3, // [182] EFFECT_REFLECT_TYPE
     -23, // [183] EFFECT_SOAK
      17, // [184] EFFECT_GROWTH
     -58, // [185] EFFECT_LAST_RESORT
     -34, // [186] EFFECT_STAT_CHANGE_ON_STATUS
       0, // [187] EFFECT_TOXIC_THREAD
       9, // [188] EFFECT_HIT_SWITCH_TARGET
     -14, // [189] EFFECT_FINAL_GAMBIT
       4, // [190] EFFECT_CHANGE_TYPE_ON_ITEM
     -15, // [191] EFFECT_COPYCAT
     -11, // [192] EFFECT_DEFOG
      12, // [193] EFFECT_HIT_ENEMY_HEAL_ALLY
      -9, // [194] EFFECT_SYNCHRONOISE
     -27, // [195] EFFECT_PSYCHO_SHIFT
     -24, // [196] EFFECT_POWER_TRICK
     -34, // [197] EFFECT_AFTER_YOU
     -10, // [198] EFFECT_BESTOW
     -24, // [199] EFFECT_ROTOTILLER
       0, // [200] EFFECT_FLOWER_SHIELD
      -3, // [201] EFFECT_SPEED_SWAP
       0, // [202] EFFECT_REVELATION_DANCE
      10, // [203] EFFECT_AURORA_VEIL
       0, // [204] EFFECT_THIRD_TYPE
     -16, // [205] EFFECT_ACUPRESSURE
       0, // [206] EFFECT_POWDER
     -25, // [207] EFFECT_BELCH
      17, // [208] EFFECT_PARTING_SHOT
       0, // [209] EFFECT_MAT_BLOCK
      10, // [210] EFFECT_STOMPING_TANTRUM
      -6, // [211] EFFECT_INSTRUCT
     -28, // [212] EFFECT_LASER_FOCUS
      -1, // [213] EFFECT_STAT_CHANGE_MAGNETIC
      29, // [214] EFFECT_STRENGTH_SAP
       0, // [215] EFFECT_PURIFY
     -12, // [216] EFFECT_FAIL_IF_NOT_ARG_TYPE
      36, // [217] EFFECT_SHORE_UP
      26, // [218] EFFECT_GEOMANCY
       0, // [219] EFFECT_FAIRY_LOCK
     -52, // [220] EFFECT_ALLY_SWITCH
      29, // [221] EFFECT_BODY_PRESS
      26, // [222] EFFECT_JUNGLE_HEALING
      15, // [223] EFFECT_LASH_OUT
      25, // [224] EFFECT_GRASSY_GLIDE
       0, // [225] EFFECT_DYNAMAX_DOUBLE_DMG
       0, // [226] EFFECT_SNIPE_SHOT
       0, // [227] EFFECT_STRUGGLE
       0, // [228] EFFECT_STUFF_CHEEKS
       1, // [229] EFFECT_GRAV_APPLE
       0, // [230] EFFECT_HYPERSPACE_FURY
       0, // [231] EFFECT_AURA_WHEEL
       0, // [232] EFFECT_PHOTON_GEYSER
     -11, // [233] EFFECT_TERRAIN_PULSE
      40, // [234] EFFECT_NO_RETREAT
       0, // [235] EFFECT_TAR_SHOT
      13, // [236] EFFECT_POLTERGEIST
       0, // [237] EFFECT_OCTOLOCK
      36, // [238] EFFECT_CLANGOROUS_SOUL
      31, // [239] EFFECT_BOLT_BEAK
      -1, // [240] EFFECT_SKY_DROP
       0, // [241] EFFECT_BEAK_BLAST
      34, // [242] EFFECT_COURT_CHANGE
     -13, // [243] EFFECT_MAX_HP_50_RECOIL
     -17, // [244] EFFECT_CHLOROBLAST
      46, // [245] EFFECT_EXTREME_EVOBOOST
      44, // [246] EFFECT_DARK_VOID
       0, // [247] EFFECT_TEATIME
       0, // [248] EFFECT_SHELL_TRAP
       0, // [249] EFFECT_HYDRO_STEAM
      55, // [250] EFFECT_REVIVAL_BLESSING
      36, // [251] EFFECT_TAKE_HEART
      23, // [252] EFFECT_COLLISION_COURSE
      15, // [253] EFFECT_CORROSIVE_GAS
      33, // [254] EFFECT_POPULATION_BOMB
      32, // [255] EFFECT_WEATHER_AND_SWITCH
       0, // [256] EFFECT_MAX_MOVE
       8, // [257] EFFECT_RAGING_BULL
      23, // [258] EFFECT_RAGE_FIST
       0, // [259] EFFECT_DOODLE
       0, // [260] EFFECT_IVY_CUDGEL
       0, // [261] EFFECT_FICKLE_BEAM
      44, // [262] EFFECT_SHED_TAIL
      30, // [263] EFFECT_UPPER_HAND
     -18, // [264] EFFECT_DRAGON_CHEER
      25, // [265] EFFECT_LAST_RESPECTS
      44, // [266] EFFECT_TIDY_UP
      -3, // [267] EFFECT_TERA_BLAST
       0, // [268] EFFECT_TERA_STARSTORM
       0, // [269] EFFECT_SHELL_SIDE_ARM
      24, // [270] EFFECT_RAPID_SPIN
       4, // [271] EFFECT_RECOIL
       0, // [272] EFFECT_SMACK_DOWN
      27, // [273] EFFECT_LIFE_DEW
      22, // [274] EFFECT_ICE_SPINNER
     -60, // [275] EFFECT_STEEL_ROLLER
      45, // [276] EFFECT_STONE_AXE
      42, // [277] EFFECT_CEASELESS_EDGE
       0, // [278] EFFECT_SPECIES_POWER_OVERRIDE
      27, // [279] EFFECT_SCALE_SHOT
       1, // [280] EFFECT_SECRET_POWER
};

#endif // GUARD_AI_DISTILL_MODEL_H
