# Crony intel: what the trainers before the boss know

A gym, the Pokémon League or a villain hideout is a chain of battles that ends
with a boss. The cronies in that chain see the player's team before the boss
does. With crony intel, each crony reports what it actually saw, and the boss
starts its battle knowing it: a species and level that was sent out, the moves
it used, the item and ability that revealed themselves, whether it outsped the
crony, and how much damage it shrugged off.

Nothing hidden is ever reported. If a crony did not see a move, the boss does
not know it.

The feature is **off by default** and uses the Trainer Hill save space, so it
and Trainer Hill cannot be enabled at the same time.

## Enabling it

1. In `include/config/save.h`, turn Trainer Hill off so its save area is free:

   ```c
   #define FREE_TRAINER_HILL                   TRUE
   ```

2. In `include/config/intel.h`, enable intel:

   ```c
   #define AI_DISTILL_INTEL 1
   ```

   Building with intel on and `FREE_TRAINER_HILL` still `FALSE` stops the build
   with an explanation. For a quick test build you can pass it on the command
   line instead: `make AI_INTEL=1`.

3. If you changed trainer data or maps, regenerate the chain table (see below).

What it costs: `sizeof(struct AiIntelSave)` bytes of save data (the current and
the previous chain), a table of `1 byte per group + 4 bytes per member` in ROM,
and two orientations of rule table. `test/save.c` prints and asserts the exact
sizes; the save format of builds with intel off is unchanged.

## Declaring chains

A chain is declared in `tools/ai-distill/intel.txt`, not in the trainer data:

```
group  1  region:emerald maps:PetalburgCity_Gym        read:class:Leader weight:160
group  9  region:emerald maps:EverGrandeCity_          read:class:Champion weight:200
group 10  region:emerald maps:AquaHideout_,SeafloorCavern_Room9 read:class:Aqua_Leader weight:224
```

* `maps:` lists map-name prefixes. Every trainer referenced by a
  `trainerbattle_*` command in a matching map becomes a reporter.
* `read:` lists the bosses. A selector is either a trainer id
  (`TRAINER_ARCHIE`) or a class (`class:Leader`, which also matches
  `Leader Frlg`; write spaces as `_`).
* `weight` is the information weight of the cronies in their own objective. It
  is stored for the future search work; the current AI does not use it.
* `region:` keeps Hoenn and Kanto chains apart. Only the compiled region's
  groups are generated, because the other region's trainer ids do not exist as
  macros in that build.

After editing the file, regenerate the table:

```
python3 tools/ai-distill/intel_groups.py            # src/data/ai_intel_groups.h
python3 tools/ai-distill/intel_groups.py --check    # fail if it is stale
```

The generated table also records which maps belong to which chain: a record is
no longer trusted once the player has left those maps.

## Script API

Every query reads the current chain's record. All of them return `0`/`FALSE`
when intel is off, so an authored branch falls through to the normal battle and
the feature stays invisible.

| Special | Input | Result |
|---|---|---|
| `AiIntelGetSeenCount` | – | how many of the player's Pokémon have been reported (0–6) |
| `AiIntelCountSeenOfType` | `VAR_0x8004` = type | how many reported Pokémon have that type |
| `AiIntelGetOrientationWeight` | `VAR_0x8004` = orientation | 0–255: how strongly the player has shown that orientation (see below) |
| `AiIntelGetHighestLevel` | – | the highest level the chain has seen |
| `AiIntelHasSeenSpecies` | `VAR_0x8004` = species | `TRUE` if that species was reported |
| `AiIntelHasSeenMove` | `VAR_0x8004` = move | `TRUE` if that move was used in front of a crony |
| `AiIntelGetConfidence` | – | 0–255, after decay: how much the record is still worth |
| `AiIntelGetHabitCount` | `VAR_0x8004` = situation, `VAR_0x8005` = action | saturating count in the player habit table (0 if unseen) |
| `AiIntelResetChain` | – | forget the record (call it at the gym entrance, on a PC, after a whiteout) |
| `AiIntelLockChain` | – | freeze the record: later reports are ignored |
| `AiIntelBufferIntroText` | – | with `AI_DISTILL_INTEL_TEXT`, writes the first reported species to `STR_VAR_1` and its first reported move to `STR_VAR_2`; returns `FALSE` if there is nothing to say |

The orientations are, in order: `0` SWEEPER, `1` SETUP, `2` SWAPPER,
`3` TECHNICAL, `4` ANCHOR. Compare a weight against a threshold you choose;
128 is a reasonable "clearly shown" line.

### Branching to a counter team

Two authored trainers, one branch:

```
MyGym_EventScript_Leader::
    setvar VAR_0x8004, 1            @ SETUP
    specialvar VAR_RESULT, AiIntelGetOrientationWeight
    goto_if_ge VAR_RESULT, 128, MyGym_EventScript_LeaderCounter
    trainerbattle_single TRAINER_LEADER_1, MyGym_Text_Intro, MyGym_Text_Defeat
    goto MyGym_EventScript_LeaderDone
MyGym_EventScript_LeaderCounter::
    trainerbattle_single TRAINER_LEADER_1_COUNTER, MyGym_Text_Intro, MyGym_Text_Defeat
MyGym_EventScript_LeaderDone::
    ...
```

The same branch can set AI flags before the battle (`setvar VAR_0x8004, ...` +
your own flag-setting special, or `setdynamicaifunc`), or show a different
message. The worked example in this tree is Norman's gym:
`data/maps/PetalburgCity_Gym/scripts.inc`, trainer `TRAINER_NORMAN_COUNTER`.

## What is recorded

For each Pokémon the player sent out, and only from what the crony saw:

* species and level;
* the moves it actually used (at most its four);
* the ability and the hold effect, once their effect revealed them;
* whether it outsped the crony's active Pokémon (compared at send-out, so a
  priority move or Trick Room can mislead it — it is a soft tell, not a fact);
* how much HP it had lost when it left the field, in four bands;
* which Pokémon led, and the order the others were sent out.

Plus the battle's style counters: switches, healing items, revives, turns.

Never recorded: IVs, EVs, nature, personality, unrevealed moves, unrevealed
items or abilities, or party members that were never sent out. A crony with an
omniscience flag (`AI_FLAG_OMNISCIENT`, `MOVE_OMNISCIENCE`, …) records only
what that flag would let the AI use anyway.

## How long it stays true

The record keeps a confidence value that only goes down:

* a report sets it to 255;
* every trainer battle since the last report costs 8, or 32 once the player has
  left the chain's maps (the record is "no longer intact": the team could have
  changed at a PC or in a box);
* walking back into the chain's maps does not restore it;
* `AiIntelResetChain` erases the record, `AiIntelLockChain` stops further
  reports (both are script calls, so the author decides when a chain is over).

The boss uses the confidence as a prior, never as certainty: a reported move is
treated as known only while the confidence is above zero, and a reported
species that is not on the field is still only a distribution over its set.

## Using it from the AI

With `AI_INTEL_TRUST_MOVES` (default `1`), a move the boss was told about is
treated as revealed in that battle: it is seeded into the AI's known-move
record at send-out, exactly like a move the AI saw used. The ability and the
hold effect are seeded the same way. Set it to `0` to keep the record purely
informational for scripts.

## The orientation classifier

`AiIntelGetOrientationWeight` asks what kind of Pokémon the player has shown,
from the revealed set only. The five orientations are SWEEPER, SETUP, SWAPPER,
TECHNICAL and ANCHOR; a Pokémon can be a mixture of several, and the result is
normalised to sum to 255.

The rules are one line each in
`tools/ai-distill/intel_orientation_rules.txt` (effect → orientation weights,
specific moves, hold effects and abilities, plus the scalar weights for "strong
move", "outsped", "level ahead" and "barely damaged"). They are compiled into a
deterministic table by

```
python3 tools/ai-distill/intel_orientations.py            # src/data/ai_intel_orientation_table.h
python3 tools/ai-distill/intel_orientations.py --check    # fail if it is stale
```

Editing the rules file and regenerating is the whole workflow; the classifier
API (`AiIntel_ClassifyMon`) does not change when the table does, so a learned
model can replace the table later.

## Save compatibility

`struct AiIntelSave` is appended to `struct SaveBlock1` inside
`#if AI_DISTILL_INTEL`. A build with intel off writes the same save as before.
A save from before intel was enabled reads as "no record" (its magic does not
match), which plays as blind. `test/save.c` asserts both sizes, and
`test/ai_intel.c` covers the record round trip, decay and reset.

## Notes

* Doubles chains work the same way; the record stores the mons by party slot.
* Link battles and recorded battles never read or write the record.
* FireRed/LeafGreen builds use the same table with `region:frlg` groups; add
  your own groups there if you use different maps.
