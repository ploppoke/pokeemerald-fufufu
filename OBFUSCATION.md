# Building with O-MVLL

O-MVLL is an LLVM IR pass plugin. This fork uses the GBA port to make selected C translation units harder to read in a disassembler. The supplied policy does not flatten control flow or protect the whole ROM. Unselected C files, hand-written assembly, and separately built assets never go through the plugin.

Scope matters when reading the results: only code, eligible literals, and the selected table fields in the files passed in `OBFUSCATE_SRCS` are transformed. Everything else is linked as before, so the ROM as a whole is not encrypted or hidden. The local string decoder and its keys are build artifacts, not secrets; recovering them does not require breaking the rest of the image.

The supplied `gba_omvll.py` policy excludes `AgbMain` and `IntrMain` and enables:

- `StringEncOptLocal()` — encodes eligible C strings and marked charmap byte arrays, then decodes them at their use sites. The policy does not request global decoding: startup (`src/crt0.s`) does not run `.init_array` constructors.
- `omvll.config.encrypt_tables` — encrypts selected fields of the four Pokémon data tables at compile time and decrypts them in the getters that read them. See [Encrypting the data tables](#encrypting-the-data-tables).
- `OpaqueConstantsBool(True)` — replaces eligible constants with expressions that reconstruct their values at runtime.
- `ArithmeticOpt(2)` — rewrites eligible operations into equivalent mixed Boolean-arithmetic expressions, with two rounds configured.
- `BasicBlockSplitWithProbability(20)` — selects basic-block splits with a 20% probability.

## Prerequisites

Follow the [gba-omvll README](https://github.com/ploppoke/gba-omvll/blob/main/README.md) and [bring-up notes](https://github.com/ploppoke/gba-omvll/blob/main/docs/bringup.md) to build the patched ARMv4T/APCS-GNU Clang, picolibc, compiler-rt builtins, and O-MVLL plugin. Build the plugin against the **same LLVM prefix** as the Clang that will load it. A system Clang of a similar version is not a substitute.

The assembler and linker are GNU `arm-none-eabi` binutils; put the Wonderful toolchain's bin directory first on `PATH` if using it. You do not need devkitARM. The Clang path requires `LTO=0`, which is the default for `make rom`.

## Quick start

Run these commands from the repository root. Adjust the paths to match your installation; the example assumes `gba-omvll`, `toolchain/llvm`, and `omvll-build` are siblings of this checkout.

```sh
export PATH="/opt/wonderful/toolchain/gcc-arm-none-eabi/bin:$PATH"
export LLVM_PREFIX="$PWD/../toolchain/llvm"
export OMVLL_PLUGIN="$PWD/../omvll-build/libOMVLL.dylib" # use your actual plugin file
export OMVLL_CONFIG="$PWD/../gba-omvll/omvll/gba_omvll.py"
export LTO=0
```

`CLANG` defaults to `$(LLVM_PREFIX)/bin/clang`. By default, picolibc is read from `$(LLVM_PREFIX)/picolibc` and the compiler runtime from `$(LLVM_PREFIX)/builtins/libclang_rt.builtins-armv4t.a`.

Build the plain Clang ROM first and save the outputs before the second build overwrites them:

```sh
make USE_CLANG=1 LTO=0 RELEASE=0 rom -j8
mkdir -p build/obfuscation-smoke/plain
cp pokeemerald.gba pokeemerald.elf pokeemerald.map build/obfuscation-smoke/plain/

make USE_CLANG=1 LTO=0 RELEASE=0 OBFUSCATE=1 \
  OBFUSCATE_SRCS='src/random.c src/util.c src/battle_message.c src/map_name_popup.c' rom -j8
```

By default, `pokeemerald.gba`, `pokeemerald.elf`, and `pokeemerald.map` are at the repo root, and objects are under `build/emerald/`. To keep independent build trees, use different `BUILD_NAME` values: for example, `BUILD_NAME=omvllcheck` uses `build/omvllcheck/` and produces `pokeomvllcheck.gba`, `.elf`, and `.map`.

`OBFUSCATE=1` is silently ignored unless `USE_CLANG=1`. List each source using its exact `src/...` path (`src/util.c`, not `util.c` or `./src/util.c`). Entries that do not match a compiled C source are silently dropped. Verify the map instead of assuming that a successful build obfuscated your files.

## What Make does

Clang preprocesses each C file, and the project's `preproc` applies its charmap and asset directives to produce a retained `.i` file. Clang then emits a retained `.s` file with `-S`. For selected files, this step loads `-fpass-plugin` from `OMVLL_PLUGIN` and passes `OMVLL_CONFIG` to the plugin. GNU `as` assembles each file, and GNU `ld` links the resulting objects.

Selected files use `.omvll.i`, `.omvll.s`, and `.omvll.o` instead of the plain suffixes. The plugin and Python policy are file prerequisites of `.omvll.o`, so changes to those files trigger rebuilds of the selected objects. Per-file `-marm` overrides such as the one for `librfu_intr.c` still apply. Test sources under `test/` are not obfuscated, and an ordinary Hydra `make check` does not exercise obfuscated game objects.

## Verify and test the result

The commands below assume the default build name, with the plain artifacts saved by the quick start and the obfuscated artifacts still at the repo root.

```sh
plain=build/obfuscation-smoke/plain

grep -E '^LOAD src/(random|util|battle_message|map_name_popup)\.o$' "$plain/pokeemerald.map"
grep -E '^LOAD .*\.omvll\.o$' pokeemerald.map
grep -E '^LOAD src/(random|util|battle_message|map_name_popup)\.o$' pokeemerald.map
grep -H '^LOAD src/assertf.o$' "$plain/pokeemerald.map" pokeemerald.map

arm-none-eabi-nm -u "$plain/pokeemerald.elf"
arm-none-eabi-nm -u pokeemerald.elf
```

The plain map should load all four `.o` files. The obfuscated map should load those four `.omvll.o` files instead. Both maps should load the plain `src/assertf.o`, and both `nm -u` commands should print nothing.

`assertf` is a macro. `BlendPalette` in `src/util.c` expands it into an `AssertfCrashScreen` call with its own `const char *fmt` literal. That literal and the call site are in `util.c`; the assertion handler in `src/assertf.c` need not be rebuilt through O-MVLL. The plain IR passes the format global to the handler. The obfuscated IR passes a RAM buffer after the local decoder runs; the object still calls `AssertfCrashScreen`. `RELEASE=1` compiles out this nonfatal assertion's diagnostic, so compare non-release builds.

```sh
arm-none-eabi-strings "$plain/pokeemerald.gba" | grep -F 'BlendPalette out of bounds:'
arm-none-eabi-strings pokeemerald.gba | grep -F 'BlendPalette out of bounds:'
```

The first command should find the diagnostic and the second should not, provided both images are non-release builds of the same source. Treat this as a per-translation-unit check only.

```sh
arm-none-eabi-objdump -dr --disassemble=BlendPalette build/emerald/src/util.omvll.o
arm-none-eabi-objdump -dr --disassemble=GetPopUpMapName build/emerald/src/map_name_popup.omvll.o
```

The first caller invokes `.L__omvll_decode` helpers before `AssertfCrashScreen`; the Celadon branch in the second invokes a local decoder before `StringCopy`. These are use-site rewrites, not changes to either consumer.

In a headless mGBA probe, an out-of-bounds `BlendPalette` call in both builds reached `AssertfCrashScreen` with the same NUL-terminated format. The plain build passed a ROM pointer; the obfuscated build passed a RAM pointer.

Boot **both** ROMs. If you have the standalone headless libmGBA boot harness described in the [bring-up notes](https://github.com/ploppoke/gba-omvll/blob/main/docs/bringup.md#patched-clang-and-boot-validation), point `MGBA_HARNESS` at your local copy. It is not the Hydra runner and is not bundled in this checkout.

```sh
MGBA_HARNESS=/path/to/mgba-gba-boot-smoke
out=build/obfuscation-smoke
"$MGBA_HARNESS" "$out/plain/pokeemerald.gba" "$out/plain-boot" 3600 > "$out/plain-boot.log" 2>&1
"$MGBA_HARNESS" pokeemerald.gba "$out/omvll-boot" 3600 > "$out/omvll-boot.log" 2>&1
```

Inspect the screenshots for the Pokémon logo or title screen, and check the logs for fatal errors or illegal instructions. Frame 3600 is only a starting point: a blank or transitional frame does not by itself mean the ROM hung. Capture nearby frames, or, if your harness accepts frames beyond 3600, append `3780 4200` to the commands above. If your harness stops at 3600 and you cannot see the sequence, boot both images interactively in mGBA. A boot smoke test is not gameplay or save validation: exercise the affected code paths in the obfuscated ROM before shipping it.

Both demonstrated ROMs reached the title screen at frame 4200. Both are padded to 33,554,432 bytes; the linker's used ROM grew from 26,910,664 to 26,928,676 bytes. Neither linked ELF had undefined symbols or an `.init_array` section.

## Inspect text and differences

[gba-tools](https://github.com/ploppoke/gba-tools) reads GBA ROMs and linked ELFs. It decodes text with the project's `charmap.txt`, attributes ELF hits to sections and symbols, and compares two images. GNU `strings` only reports printable ASCII runs; it cannot decode the game's charmap, and most game text is not stored as ASCII. The toolkit dumps both images; it does not deobfuscate transformed code. Use it to separate what this policy changes from what it leaves readable.

Install from its checkout (`python3 -m pip install .`, or run `python3 -m gba_tools` in place); Python 3.10 or later is required. `--target-tree` points at a source tree containing `charmap.txt`, and `--profile clang` matches this build's layout. The output below is from one local build; counts, offsets, and symbol addresses vary between builds.

```sh
plain=build/obfuscation-smoke/plain

gba-strings "$plain/pokeemerald.elf" --target-tree . --profile clang --count
# profile: clang
# total: 149880
# ascii: 5906
# pokemon: 143974

gba-strings "$plain/pokeemerald.elf" --target-tree . --profile clang \
  --mode pokemon --match 'The save file is corrupted' --limit 1
# 0x006CD6C3 0x086CC6C3 .rodata gText_SaveFileCorrupted [pokemon] The save file is corrupted. The\nprevious save file will be loaded.

gba-text decode "$plain/pokeemerald.elf" 0x086CC6C3 --length 67 --target-tree .
# The save file is corrupted. The\nprevious save file will be loaded.
```

The ASCII count is what `strings` can find. The Pokémon-mode count covers every span the charmap decoder can read, including compressed data and graphics that happen to decode; treat rows as leads unless a symbol or a known location corroborates them. `gba-text decode` reads one exact location.

### In-game charmap text

The original pass admitted constant byte arrays ending in `00`. `COMPOUND_STRING` instead produces a `static const u8[]` in a `.rodata.compound_string.*` section with a final `FF`; `00` inside it can be a space. A plain build and an old-plugin build of `map_name_popup.c` both passed the same unmodified array to `StringCopy` in `GetPopUpMapName`. A separate IR check found the same old behavior for `const u8 *` and `const char *` arguments: a cast does not change the array or its terminator.

The GBA policy now marks those sections for local encoding. The pass requires a TU-local constant with one direct call-argument use and decodes all bytes, including `FF`, into a RAM buffer. Named arrays without the marker, externally linked strings, and shared arrays in pointer tables are not covered by this extension.

The plain game has one copy of `CELADON DEPT.` at ROM address `0x083BEE6C`. [gba-tools](https://github.com/ploppoke/gba-tools) identifies `sCompoundString_2f4377bb2d5d1b30` in the plain ELF and finds no match in the obfuscated ELF:

```sh
gba-strings "$plain/pokeemerald.elf" --target-tree . --profile clang \
  --mode pokemon --match 'CELADON DEPT.'
gba-strings pokeemerald.elf --target-tree . --profile clang \
  --mode pokemon --match 'CELADON DEPT.'

python3 - "$plain/pokeemerald.gba" pokeemerald.gba <<'PY'
from pathlib import Path
import sys

text = bytes.fromhex("BD BF C6 BB BE C9 C8 00 BE BF CA CE AD FF")
for path, expected in zip(sys.argv[1:], (1, 0)):
    count = Path(path).read_bytes().count(text)
    print(path, count)
    assert count == expected
PY
```

A headless mGBA probe called the linked `GetPopUpMapName` twice with a synthetic Celadon department-store `MapHeader`. Both builds returned the same 14 bytes, including the space and final `FF`, on both calls. This exercised the decoder and its already-decoded path; it was not a visit to the map in live gameplay.

In the same build, one `WALLY` call-site copy from `battle_message.c` was encoded, but seven copies of its charmap bytes remained. The unselected `The save file is corrupted` message was still readable with `gba-strings --mode pokemon`, even though ordinary `strings` cannot read it. To compare ASCII strings between the ELFs:

```sh
gba-diff "$plain/pokeemerald.elf" pokeemerald.elf --target-tree . \
  --left-profile clang --right-profile clang \
  --kind strings --mode ascii --samples 5
```

Compare images built from the same source revision; unrelated layout or source changes also alter the string inventory. A smaller ASCII inventory is evidence that selected literals were encoded, not proof that game text was hidden.

For changes that belong in source, [PKA](https://github.com/ploppoke/PatchouliKnowledgeAdvance) (`pka`) stages guarded edits in a copy of a Git-pinned decomp checkout, rebuilds with plain Clang rather than O-MVLL, and verifies the rebuilt ROM; it does not patch the built image.

## Encrypting the data tables

`StringEncOptLocal` only reaches literals that a translation unit owns. The larger plaintext reserve is the game data: `gSpeciesInfo`, `gAbilitiesInfo`, `gMovesInfo`, and `gItemsInfo` carry every species, ability, move, and item name and description, plus base stats, prices, heights, and weights, with no obfuscation at all.

`omvll.config.encrypt_tables` in `omvll/gba_omvll.py` encrypts selected fields of those four tables at compile time and decrypts them where they are read. Each field is named by byte offset and size, and a per-field key is mixed into a per-element mask:

| kind | example fields | compiled as |
| --- | --- | --- |
| `scalar` | `baseHP`, `price`, `height`, `flingPower` | per-load XOR with an inline mask; no helper |
| `inline_string` | `speciesName`, `categoryName`, ability `name` | 13–17 byte copy into a RAM ring buffer |
| `pointer_string` | move/item/ability `name`, every `description` | 32–256 byte copy into a RAM ring buffer |

The initializer is encrypted, so the ROM does not contain the plain bytes. Decryption happens at each load. Ring buffers and their indices go to `.sbss` through `ring_section` and `local_decode_section`, so IWRAM is untouched.

Because decryption is attached to loads inside the table's own translation unit, all access has to go through that unit. This fork replaced scattered `gMovesInfo[id].name` and `gSpeciesInfo[id].baseHP` reads with `GetMoveName()`, `GetSpeciesBaseHP()`, and the matching getters for the other three tables. **A new direct read of an encrypted field in another file returns ciphertext** — add it to the table's translation unit as a getter instead.

The table pass is on by default: `make obfuscate` and `make obfuscate-release` select the four-file demo set plus `src/pokemon.c`, `src/move.c`, and `src/item.c` (see `DEFAULT_OBFUSCATE_SRCS`). Set `OBFUSCATE_SRCS` explicitly to override, and omit those three files to leave the tables readable.

### Static result

Release build, plain versus encrypted, counting byte patterns over the whole image:

| probe | plain ROM | encrypted ROM |
| --- | ---: | ---: |
| non-zero 6-byte base-stat vectors identical in `gSpeciesInfo` | 1,571 of 1,571 | 0 of 1,571 |
| Bulbasaur stats `45 49 49 45 65 65` | 1 | 0 |
| Charizard stats `78 84 78 100 109 85` | 3 | 0 |
| species name `Bulbasaur` | 1 | 0 |
| species name `Charizard` | 4 | 0 |
| category name `Flame` | 9 | 0 |
| ability name `Static` | 1 | 0 |
| move name `Thunderbolt` | 4 | 0 |
| item name `Poké Ball` | 1 | 0 |
| ability description `Summons rain in battle.` | 1 | 0 |
| move description `Pounds the foe with…` | 1 | 0 |

Both debug and release pairs give the same 0-of-1,571 result. To re-run the base-stat check, read the `gSpeciesInfo` symbol from each ELF and compare stride-264 entries:

```sh
python3 - <<'PY'
from pathlib import Path
plain = Path("build/obfuscation-smoke/plain-release/pokeemerald-release.gba").read_bytes()
obf   = Path("build/obfuscation-smoke/omvll-release/pokeemerald-release.gba").read_bytes()
# gSpeciesInfo base address from arm-none-eabi-nm, minus the 0x08000000 ROM base
for species, stats in ((1, bytes.fromhex("2d31312d4141")),      # Bulbasaur
                       (6, bytes.fromhex("4e544e646d55"))):     # Charizard
    print(species, plain.count(stats), obf.count(stats))
PY
```

### Runtime result

A headless libmGBA probe boots each ROM for 600 frames, then calls the getter with interrupts and DMA disabled and stops at a sentinel return address. Because the getters are linked in both images, plain and encrypted runs are called at the same source-level function.

Both images return identical, correct game text: `Pikachu` for species 19, `Static` for ability 9, `Thunderbolt` for move 55, `Poké Ball` for item 1, and the Thunderbolt description, byte-for-byte including the `FF` terminator and the `1B` (`é`) in `Poké Ball`. Base HP reads 35 in both.

Both release images also boot through the title screen: at frame 4200 they show the same Pokémon Emerald screen, with the encrypted image about one fade phase behind at frame 3600, where it is still white. A blank frame at a fixed frame number is a phase difference, not a hang; capture a later frame before concluding anything.

### Cost

| | plain | encrypted | delta |
| --- | ---: | ---: | ---: |
| ROM used by `ld` | 26,818,696 | 26,890,544 | +71,848 (+0.27%) |
| EWRAM | 229,184 | 233,309 | +4,125 |
| IWRAM | 28,356 | 28,356 | 0 |

The 4,125 EWRAM bytes are ten decode ring buffers (4,056 bytes of data) and their ten 4-byte indices; the remaining 29 bytes are section alignment. Cycle counts below are `ARMCore::cycles` deltas from the same probe, per call, with one frame equal to 280,896 cycles:

| getter | field | plain | encrypted | delta | share of a frame |
| --- | --- | ---: | ---: | ---: | ---: |
| `GetSpeciesBaseHP` | scalar `u8` | 144 | 441 | +297 | 0.16% |
| `GetSpeciesName` | inline 13 B | 152 | 2,501 | +2,349 | 0.89% |
| `GetAbilityName` | inline 17 B | 37 | 2,414 | +2,377 | 0.86% |
| `GetMoveName` | pointer 32 B | 53 | 2,950 | +2,897 | 1.05% |
| `GetItemName` | pointer 32 B | 57 | 2,255 | +2,198 | 0.80% |
| `GetItemDescription` | pointer 160 B | 57 | 8,536 | +8,479 | 3.04% |
| `GetMoveDescription` | pointer 160 B | 55 | 11,991 | +11,936 | 4.27% |
| `GetSpeciesPokedexDescription` | pointer 256 B | 158 | 27,622 | +27,464 | 9.84% |

A string getter decodes its whole configured `size` on every call, not just up to the terminator, so cost tracks `size` and not the string length. That is deliberate: a caller that copies the full field sees the same bytes as before. It also means a per-frame descriptor read is expensive — one Pokédex description per frame spends about 10% of the frame. Name getters cost about 1%, and the scalar mask is free at that scale. Measure your own call sites before extending the encrypted set to more tables, and shrink `size` if your longest description is shorter.

The numbers come from a libmGBA probe; mGBA is not a cycle-accurate ARM7TDMI, so treat the ratios as the useful part and re-measure on hardware for a shipping budget.

## Choosing files and measuring cost

Start with one or two self-contained, non-critical C files and expand only after testing them. The four files above are a demonstration, not a recommendation to obfuscate every hot path. Avoid starting with startup, interrupt, flash/save, timing-sensitive, or inline-assembly-heavy code.

Code size, stack use, and runtime overhead depend on what each pass finds in the selected files. Compare GNU `ld`'s **used** ROM, EWRAM, and IWRAM figures rather than the padded `.gba` sizes, and measure hot paths on hardware before enabling more files.

## Limitations

This is not anti-debugging, anti-tamper, or a way to keep secrets. Only the selected translation units are transformed; unselected code and data, including in-game text, scripts, graphics, maps, and audio, are left as they were, and [gba-tools](https://github.com/ploppoke/gba-tools) can read the remaining text directly. The local decoder and the data it produces can be recovered at runtime. String keys and randomized choices are build artifacts, not secrets or a guarantee that each rebuild differs. Other translation units can retain copies of strings, and retained `.i` and `.s` files can expose plaintext or make the transformation easier to reverse. Symbols and linker maps expose code layout. Encrypting the tables raises the effort of finding a species, move, item, or ability by its bytes, and nothing more: the mask, the keys, and the getters that undo them are all in the image, and a debugger that watches a getter return sees plaintext. Do not distribute intermediate `.i` or `.s` files or unstripped ELFs.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| Clang cannot load the plugin, reports missing LLVM symbols, or crashes in it | Check which binary `CLANG` points to. Rebuild the plugin against that compiler's exact LLVM prefix. |
| Missing config or Python initialization/import error | Use an absolute `OMVLL_CONFIG` path to `omvll/gba_omvll.py`. Check that the plugin's matching Python runtime is installed and usable; see the toolchain bring-up notes for its build dependencies. |
| Odd errors after replacing Clang or changing its target libraries | Use a fresh `BUILD_NAME`. The compiler stamp tracks GCC versus Clang, not a replacement of Clang at the same path. |
| No `.omvll.o` inputs, or the wrong files appear in the map | Pass both `USE_CLANG=1` and `OBFUSCATE=1`, use exact `src/...` paths, and read the map for the ROM and `BUILD_NAME` you just built. |
| The literal check does not distinguish the images | Confirm both builds are non-release (a release build compiles `assertf` formats out), that the plain ROM contains the literal, and that the selected TU is linked as `.omvll.o`. Check for a duplicate in an unselected TU. |
| `gba-strings` finds no game text | Pass `--target-tree` or `--charmap` and use `--mode pokemon`; ASCII mode cannot decode the charmap. Use `--profile clang` for this build. |
| The ROM does not boot | Check the plain Clang ROM first. If only the obfuscated ROM fails, reduce the selection, rebuild, and retest one file at a time to isolate the regression. |
