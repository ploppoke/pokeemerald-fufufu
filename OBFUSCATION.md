# Building with O-MVLL

O-MVLL is an LLVM IR pass plugin. This fork can use the GBA port to make selected C translation units harder to read in a disassembler. It does **not** perform control-flow graph (CFG) flattening or protect the whole ROM. Unselected C files, hand-written assembly, and data such as maps, graphics, scripts, and in-game text do not go through the plugin.

Scope matters when reading the results: only code and eligible literals in the files passed in `OBFUSCATE_SRCS` are transformed. Everything else is linked as before, so the ROM as a whole is not encrypted or hidden. The local string decoder and its keys are build artifacts, not secrets; recovering them does not require breaking the rest of the image.

The supplied `gba_omvll.py` policy excludes `AgbMain` and `IntrMain` and enables:

- `StringEncOptLocal()` — encodes eligible string literals in the selected translation units and decodes them at their use sites. Other translation units keep their own copies. Global mode is off because the ROM's startup code (`src/crt0.s`) does not run `.init_array` constructors.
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
make USE_CLANG=1 rom -j8
mkdir -p build/obfuscation-smoke/plain
cp pokeemerald.gba pokeemerald.elf pokeemerald.map build/obfuscation-smoke/plain/

make USE_CLANG=1 OBFUSCATE=1 OBFUSCATE_SRCS='src/random.c src/util.c' rom -j8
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

grep -E '^LOAD src/(random|util)\.o$' "$plain/pokeemerald.map"
grep -E '^LOAD .*\.omvll\.o$' pokeemerald.map
grep -E '^LOAD src/(random|util)\.o$' pokeemerald.map

arm-none-eabi-nm -u "$plain/pokeemerald.elf"
arm-none-eabi-nm -u pokeemerald.elf
```

The plain map should load `src/random.o` and `src/util.o`. The obfuscated map should show exactly `src/random.omvll.o` and `src/util.omvll.o` as its `.omvll.o` inputs, and the third `grep` should find neither plain object. Both `nm -u` commands should succeed without printing anything.

A known ASCII diagnostic from `src/util.c` is a useful check that the selected object changed, but it says nothing about game text. In a release build (`RELEASE=1`), `NDEBUG` selects an empty assert message handler, so the format string is not emitted; and much in-game text is not an ASCII C literal at all.

```sh
arm-none-eabi-strings "$plain/pokeemerald.gba" | grep -F 'BlendPalette out of bounds:'
arm-none-eabi-strings pokeemerald.gba | grep -F 'BlendPalette out of bounds:'
```

The first command should find the diagnostic and the second should not, provided both images are non-release builds of the same source. Treat this as a per-translation-unit check only.

```sh
arm-none-eabi-objdump -dr build/emerald/src/util.omvll.o
arm-none-eabi-objdump -dr build/emerald/src/random.omvll.o
```

In the disassembly, look for `.L__omvll_decode` helpers and compare transformed constant/arithmetic sequences with the same functions in the plain `.o` files. Also check a diagnostic from an unselected file in both images; it should remain. These checks show that the passes changed the selected code and left the rest alone; they do not show that it still behaves correctly.

Boot **both** ROMs. If you have the standalone headless libmGBA boot harness described in the [bring-up notes](https://github.com/ploppoke/gba-omvll/blob/main/docs/bringup.md#patched-clang-and-boot-validation), point `MGBA_HARNESS` at your local copy. It is not the Hydra runner and is not bundled in this checkout.

```sh
MGBA_HARNESS=/path/to/mgba-gba-boot-smoke
out=build/obfuscation-smoke
"$MGBA_HARNESS" "$out/plain/pokeemerald.gba" "$out/plain-boot" 3600 > "$out/plain-boot.log" 2>&1
"$MGBA_HARNESS" pokeemerald.gba "$out/omvll-boot" 3600 > "$out/omvll-boot.log" 2>&1
```

Inspect the screenshots for the Pokémon logo or title screen, and check the logs for fatal errors or illegal instructions. Frame 3600 is only a starting point: a blank or transitional frame does not by itself mean the ROM hung. Capture nearby frames, or, if your harness accepts frames beyond 3600, append `3780 4200` to the commands above. If your harness stops at 3600 and you cannot see the sequence, boot both images interactively in mGBA. A boot smoke test is not gameplay or save validation: exercise the affected code paths in the obfuscated ROM before shipping it.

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

Text in unselected translation units remains in the obfuscated image, and looking it up needs no deobfuscation:

```sh
gba-strings pokeemerald.gba --target-tree . --profile clang \
  --mode pokemon --match 'The save file is corrupted' --limit 1
# 0x006CDBDB 0x086CDBDB [pokemon] The save file is corrupted. The\nprevious save file will be loaded.
```

That is the expected result for the current policy, which transforms only `src/random.c` and `src/util.c`. To see what did change, compare ASCII strings between the ELFs:

```sh
gba-diff "$plain/pokeemerald.elf" pokeemerald.elf --target-tree . \
  --left-profile clang --right-profile clang \
  --kind strings --mode ascii --samples 5
```

Compare images built from the same source revision; unrelated layout or source changes also alter the string inventory. A smaller ASCII inventory is evidence that selected literals were encoded, not proof that game text was hidden.

For changes that belong in source, [PKA](https://github.com/ploppoke/PatchouliKnowledgeAdvance) (`pka`) stages guarded edits in a copy of a Git-pinned decomp checkout, rebuilds with plain Clang rather than O-MVLL, and verifies the rebuilt ROM; it does not patch the built image.

## Choosing files and measuring cost

Start with one or two self-contained, non-critical C files and expand only after testing them. The `random.c`/`util.c` pair is an integration example, not a recommendation to obfuscate every hot path. Avoid starting with startup, interrupt, flash/save, timing-sensitive, or inline-assembly-heavy code.

Code size, stack use, and runtime overhead depend on what each pass finds in the selected files. Compare GNU `ld`'s **used** ROM, EWRAM, and IWRAM figures rather than the padded `.gba` sizes, and measure hot paths on hardware before enabling more files.

## Limitations

This is not anti-debugging, anti-tamper, or a way to keep secrets. Only the selected translation units are transformed; unselected code and data, including in-game text, scripts, graphics, maps, and audio, are left as they were, and [gba-tools](https://github.com/ploppoke/gba-tools) can read the remaining text directly. The local decoder and the data it produces can be recovered at runtime. String keys and randomized choices are build artifacts, not secrets or a guarantee that each rebuild differs. Other translation units can retain copies of strings, and retained `.i` and `.s` files can expose plaintext or make the transformation easier to reverse. Symbols and linker maps expose code layout. Do not distribute intermediate `.i` or `.s` files or sensitive ELF/map files.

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
