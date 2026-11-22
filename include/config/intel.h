#ifndef GUARD_CONFIG_INTEL_H
#define GUARD_CONFIG_INTEL_H

// Crony intel: trainers inside an authored chain (a gym, the league, a
// hideout) report what they actually saw of the player to the chain's boss.
// See docs/tutorials/ai_intel.md. Off by default: with this at 0 no save byte, no code
// path and no table entry is used.
//
// The feature reuses the Trainer Hill save area, so it and Trainer Hill are
// mutually exclusive. Turn Trainer Hill off in include/config/save.h:
//     #define FREE_TRAINER_HILL TRUE
#ifndef AI_DISTILL_INTEL
#define AI_DISTILL_INTEL 0
#endif

// Optional acknowledgement line in the boss's intro text ("my trainers told me
// about your ..."). Off by default; needs an authored string and script call.
#ifndef AI_DISTILL_INTEL_TEXT
#define AI_DISTILL_INTEL_TEXT 0
#endif

// Minimal use in the existing AI: when 1, moves the boss was told about count
// as revealed for that battle (they are seeded into the AI's known-move
// record). 0 keeps the record purely informational for scripts.
#ifndef AI_INTEL_TRUST_MOVES
#define AI_INTEL_TRUST_MOVES 1
#endif

// Control arm for "did the boss change because of what the cronies saw": when 0
// the feature keeps its save layout (saves stay interchangeable with the
// feature on) and every observation hook runs, but no crony report is ever
// written, so scripts read a blind record. Off-switching the whole feature
// instead changes the SaveBlock1 layout.
#ifndef AI_DISTILL_INTEL_REPORTING
#define AI_DISTILL_INTEL_REPORTING 1
#endif

#ifdef AI_INTEL_BUILD
// make AI_INTEL=1: enable the feature and free its save area in one step.
// Never set for a shipping build.
#undef AI_DISTILL_INTEL
#define AI_DISTILL_INTEL 1
#undef FREE_TRAINER_HILL
#define FREE_TRAINER_HILL TRUE
#if IS_FRLG
#undef FREE_TRAINER_TOWER
#define FREE_TRAINER_TOWER TRUE
#endif
#endif

#if AI_DISTILL_INTEL && !FREE_TRAINER_HILL
#error "AI_DISTILL_INTEL reuses the Trainer Hill save area and Trainer Hill is enabled: set FREE_TRAINER_HILL to TRUE in include/config/save.h (intel and Trainer Hill are mutually exclusive)."
#endif
#if AI_DISTILL_INTEL && IS_FRLG && !FREE_TRAINER_TOWER
#error "AI_DISTILL_INTEL on FRLG also reuses the Trainer Tower save area: set FREE_TRAINER_TOWER to TRUE in include/config/save.h."
#endif

#endif // GUARD_CONFIG_INTEL_H
