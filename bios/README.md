# arqPSX open BIOS

This directory builds a replacement BIOS from source. Its implementation is
GPL-2.0-or-later, with PCSX-Redux OpenBIOS (MIT) references and adaptations noted
in the source. The kanji font is the public-domain Shinonome font; the custom
intro uses Chakra Petch (OFL-1.1) lettering and generated audio. The original
card/audio browser uses the same font; `shell-font.py` can regenerate its
committed bitmap header with Pillow and the initialized arqulators submodule.

`NOTICE` contains the third-party notices and is embedded verbatim in the ROM,
so a core containing the BIOS also contains those notices. The project GPL
license is in `../LICENSE`. Keep both files with source distributions.

The reference implementation is **not a clean-room reference**: PCSX-Redux
[documents its reverse-engineering origins](https://github.com/pcsx-redux/nugget/blob/main/openbios/README.md).
Open licensing and source provenance should not be described as a legal
certification or as proof of independent clean-room development. No commercial
BIOS dump is an input to this build or to the automated card tests.

## Build

```sh
./bios/build.sh
```

This uses the `arq_psx-mips` Docker image, builds a 512 KiB ROM, and regenerates
`src/bios-image.c`. `bios.ld` limits kernel RAM to addresses below `0xdf80`;
cold device/browser/library services use ROM code to preserve that limit.
A save state holds the kernel in RAM, so one made with an older image goes on with a
newer one only while no address in RAM or ROM moves: small additions go in
`.romlate`, after the rest.
Kernel control blocks use the separate fixed E000–FFFF arena. Both generated files must accompany BIOS source changes.

## Memory-card regression tests

```sh
cmake -S . -B build-card -DARQ_PSX_VULKAN=OFF
cmake --build build-card --target openbios-card-test cd-speed-test
ctest --test-dir build-card --output-on-failure
```

The test boots a generated PS-X executable, calls the actual built-in BIOS's
MIPS A0/B0/C0 vectors, and uses disposable in-memory cards. It needs no game,
external BIOS, SDK library or existing save. Run all groups in one process with
`build-card/openbios-card-test`, or select a group by name. `PSX_MODE` and
`PSX_JIT` select the usual CPU modes.

See [the current compatibility audit](../docs/openbios-compatibility.md) and
[all dispatch slots](../docs/openbios-dispatch.md) for verified behavior and
remaining hardware/revision limits. The [first card audit](../docs/openbios-audit.md)
retains the original save-cycle evidence.
