# Building with O-MVLL

O-MVLL is an LLVM IR pass plugin. This fork can use the GBA port to make selected C translation units harder to read in a disassembler. It does **not** perform control-flow graph (CFG) flattening or protect the whole ROM. Unselected C files and hand-written assembly do not go through the plugin.

The supplied `gba_omvll.py` policy excludes `AgbMain` and `IntrMain` and enables:

- `StringEncOptLocal()` — encodes eligible string literals and decodes them at their use sites. Global mode is off because the ROM's startup code (`src/crt0.s`) does not run `.init_array` constructors.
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

Compare a known ASCII diagnostic from `src/util.c` in the two ROMs. The first command should find it and the second should print no match. This check is inconclusive if the plain ROM does not contain it (for example, in a release build). Much in-game text uses a custom charmap, so `strings` is not a general check for GBA text.

```sh
arm-none-eabi-strings "$plain/pokeemerald.gba" | grep -F 'BlendPalette out of bounds:'
arm-none-eabi-strings pokeemerald.gba | grep -F 'BlendPalette out of bounds:'

arm-none-eabi-objdump -dr build/emerald/src/util.omvll.o
arm-none-eabi-objdump -dr build/emerald/src/random.omvll.o
```

In the disassembly, look for `.L__omvll_decode` helpers and compare transformed constant/arithmetic sequences with the same functions in the plain `.o` files. These checks show that the passes changed code; they do not show that it still behaves correctly.

Boot **both** ROMs. If you have the standalone headless libmGBA boot harness described in the [bring-up notes](https://github.com/ploppoke/gba-omvll/blob/main/docs/bringup.md#patched-clang-and-boot-validation), point `MGBA_HARNESS` at your local copy. It is not the Hydra runner and is not bundled in this checkout.

```sh
MGBA_HARNESS=/path/to/mgba-gba-boot-smoke
out=build/obfuscation-smoke
"$MGBA_HARNESS" "$out/plain/pokeemerald.gba" "$out/plain-boot" 3600 > "$out/plain-boot.log" 2>&1
"$MGBA_HARNESS" pokeemerald.gba "$out/omvll-boot" 3600 > "$out/omvll-boot.log" 2>&1
```

Inspect the screenshots for the Pokémon logo or title screen, and check the logs for fatal errors or illegal instructions. Frame 3600 is only a starting point: a blank or transitional frame does not by itself mean the ROM hung. Capture nearby frames, or, if your harness accepts frames beyond 3600, append `3780 4200` to the commands above. If your harness stops at 3600 and you cannot see the sequence, boot both images interactively in mGBA. A boot smoke test is not gameplay or save validation: exercise the affected code paths in the obfuscated ROM before shipping it.

## Choosing files and measuring cost

Start with one or two self-contained, non-critical C files and expand only after testing them. The `random.c`/`util.c` pair is an integration example, not a recommendation to obfuscate every hot path. Avoid starting with startup, interrupt, flash/save, timing-sensitive, or inline-assembly-heavy code.

Code size, stack use, and runtime overhead depend on what each pass finds in the selected files. Compare GNU `ld`'s **used** ROM, EWRAM, and IWRAM figures rather than the padded `.gba` sizes, and measure hot paths on hardware before enabling more files.

## Limitations

This is not anti-debugging, anti-tamper, or a way to keep secrets. The local decoder and the data it produces can be recovered at runtime. String keys and randomized choices are build artifacts, not secrets or a guarantee that each rebuild differs. Other translation units can retain copies of strings, and retained `.i` and `.s` files can expose plaintext or make the transformation easier to reverse. Symbols and linker maps expose code layout. Do not distribute intermediate `.i` or `.s` files or sensitive ELF/map files.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| Clang cannot load the plugin, reports missing LLVM symbols, or crashes in it | Check which binary `CLANG` points to. Rebuild the plugin against that compiler's exact LLVM prefix. |
| Missing config or Python initialization/import error | Use an absolute `OMVLL_CONFIG` path to `omvll/gba_omvll.py`. Check that the plugin's matching Python runtime is installed and usable; see the toolchain bring-up notes for its build dependencies. |
| Odd errors after replacing Clang or changing its target libraries | Use a fresh `BUILD_NAME`. The compiler stamp tracks GCC versus Clang, not a replacement of Clang at the same path. |
| No `.omvll.o` inputs, or the wrong files appear in the map | Pass both `USE_CLANG=1` and `OBFUSCATE=1`, use exact `src/...` paths, and read the map for the ROM and `BUILD_NAME` you just built. |
| The literal check does not distinguish the images | Confirm that the plain ROM contains that ASCII literal and the selected TU is linked as `.omvll.o`. Check for a duplicate in an unselected TU. |
| The ROM does not boot | Check the plain Clang ROM first. If only the obfuscated ROM fails, reduce the selection, rebuild, and retest one file at a time to isolate the regression. |
