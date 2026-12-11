# Deluge plugin ABI (tier 1)

A versioned, plain-C boundary between the firmware (the **host**) and a DSP kernel (the **plugin**),
built so the same kernel source can be compiled straight into the firmware today and, later, as a
position-independent blob loaded from the SD card into SDRAM (the tier-2 loader proven by the #37
spike). Tier 1 is only the internal contract; nothing here loads code at runtime yet.

Two kinds of plugin exist: **insert FX** (`DelugeFxPlugin`, stereo in-place render at the end of the
distortion stage) and **source plugins** (`DelugeSourcePlugin`, a per-voice oscillator). The ABI and the
.dlp format still define source plugins, but `local-fixes` has no host side for them: it went with the Plaits
drums (`OscType::DRUM`), removed on 2026-12-10. See [Source plugins](#source-plugins).

```
plugin/plugin_abi.h            the ABI: host API table, FX context, param info, both plugin descriptors (C, freestanding)
plugin/plugin_blob.h           the .dlp container: header/table layout, validation, and binding a file to the above
plugin/plugin.ld               links a kernel into one relocation-free image (.text + .rodata) at address 0
plugin/fx/<name>.{h,c}         insert-FX kernels - plain C, no globals/statics/libc, firmware only via the API table
plugin/host/builtin_fx.h       constexpr descriptors (incl. param tables) for the FX kernels compiled in
plugin/host/fx_plugin_bank.h   the FX registry: assigns each plugin its slots in the shared param bank, and the
                               constexpr lookups everything else derives names/defaults from
plugin/host/plugin_host.*      the firmware's API table, FxPluginSlot / FxPluginChain, and
                               which descriptor is active (built-in, or one loaded from the card)
plugin/host/plugin_loader.*    the boot-time PLUGINS/ scan: read, validate, place in SDRAM, swap in for a built-in
plugin/check_freestanding.sh   builds each kernel as a blob would be and fails on any contract breach
plugin/tools/pack_dlp.py       builds a kernel into a .dlp and verifies the file reads back as the descriptor it came from
plugin/tools/dump_builtin_*    the built-in descriptors as JSON, so the packer has no second copy of the names
plugin/tools/read_dlp.c        parses a .dlp with plugin_blob.h (the loader's own code) and prints what it binds
plugin/tools/push_dlp.py       copies blobs onto a connected Deluge's card over USB MIDI, no card removal
```

## The param bank

The firmware reserves `params::kNumFxPluginParams` shared unpatched params
(`UNPATCHED_FX_PLUGIN_PARAM_FIRST` onwards) and `fx_plugin_bank.h` hands them out, in registry order, to
the built-in plugins. A plugin declares its params once, as `DelugeFxParamInfo` (OLED name, 7-segment
name, XML attribute, default), and from that single table the firmware derives:

| formerly a hand edit in | now |
|---|---|
| `param.cpp` display name table | `getParamDisplayName()` asks the bank |
| `param.cpp` `paramNameForFile` / `fileStringToParam` | bank lookup (constexpr, so the round-trip `static_assert` still covers it) |
| `mod_controllable_audio.cpp` defaults, XML write, XML read | loops over the bank |
| `menus.cpp` menu item + three Distortion menus | `FxPluginParam` items, one per slot, appended to every Distortion menu |
| `automation_view.cpp` both lists + counts | bank entries generated into the lists |
| `strings.h` / `english.json` / `seven_segment.json` | nothing - names come from the plugin |

Because the params live in the ordinary unpatched set, automation, MIDI learn, mod-knob assignment
and preset/song saving all work as for any other param. XML stays compatible: the attribute is the
plugin's `fileName`, so a song saved before the bank existed (`tapeSaturation="..."`) reads back
unchanged.

The plugin also gets an optional `isActive(params)` so it can declare when it is off (tape: knob at
minimum); the host bypasses it then and it costs nothing.

## The contract a kernel must keep

- **No globals, no statics, no libc.** All state lives in a host-owned block (`stateSize` /
  `voiceStateSize` bytes) and everything else comes in through the argument list. This is what leaves
  a blob with no relocations that need a load address and no GOT; `check_freestanding.sh` asserts it
  (no `.data`/`.bss`/`.got`, no undefined symbols, no absolute relocations - PC-relative calls between
  the kernel's own functions and references to its own `.rodata` are fine, a link fixes those to
  constant offsets).
- **Firmware only through `DelugePluginHostApi`.** Lookup tables and other firmware helpers are
  reached through function pointers, never linked. The spike measured one host call per sample as
  free once warm. Float kernels get `exp2f` and a sine table this way; anything else from libm is an
  import the check script will reject.
- **No integer division.** Cortex-A9 has no integer divide, so a `/` on integers silently imports
  `__aeabi_uidiv`/`__aeabi_uldivmod` from libgcc - the check script catches it; write a
  shift-subtract loop (see `udiv64by32` in `tape_saturation.c`) or move it to the host. Float
  division and `__builtin_sqrtf` are single VFP instructions and fine (the firmware and the check
  script both build with `-fno-math-errno`-equivalent flags so sqrt is never a call).
- **Float is allowed, but the toolchain flags are part of the ABI.** Both sides are
  `-mfloat-abi=hard -mfpu=neon -funsafe-math-optimizations -ffast-math`; samples, params and pitch still cross the
  boundary as integers. The float flags are not taste: `-funsafe-math-optimizations` is what lets GCC use NEON
  instead of VFP for single precision, and NEON is not IEEE (it flushes denormals), so the same kernel source
  built without them computes slightly different numbers. That is measurable - the drums blob's boot self-check
  disagreed with the built-in until `pack_dlp.py` used the firmware's float flags.
- **No pointer tables in the kernel.** A `static const` array of function pointers or strings is a
  table of absolute addresses; descriptors with names and entry points live host-side (or, for a
  blob, get built by the loader from offsets in the file header). Small constant lookup tables of
  plain numbers are fine (GCC may put a `switch` in `.rodata`; that is a PC-relative reference).
- `(int32_t)(((int64_t)a * b) >> 32)` is the portable spelling of the firmware's
  `multiply_32x32_rshift32` (`smmul`); GCC emits the same instruction.
- FX reset semantics: the host calls `reset()` whenever the FX goes from off to on, then `render()`
  every block while it stays on. Off blocks never reach the kernel.
- Source voice semantics: `init(model, seed)` on a fresh voice, `trigger(accent)` per hit (also on a
  voice that is still ringing - a retrigger must not clear the resonators), `render()` every block
  until it returns 0, after which the host frees the voice. Each `render` gets `scratchSize` bytes of
  host-lent working memory valid for that call only (the drums put their float render buffer and the
  ring-mod hi-hat's two temporaries there rather than in the voice).

## The .dlp container (tier 2, in progress)

A `.dlp` is a descriptor turned into position-independent data: the same fields `DelugeFxPlugin` /
`DelugeSourcePlugin` carry, but every pointer replaced by an offset, because the file gets copied to
whatever SDRAM address is free.

```
+0                header   magic "DLPB", container format version, ABI version, kind, sizes, CRC-32
                  desc     DelugeFxBlobDesc | DelugeSourceBlobDesc - sizes and entry points
                  tables   param / model rows, names as string-table offsets
                  strings  every name once, NUL-terminated (offset 0 means NULL: the header sits there)
+imageOffset      image    .text + .rodata exactly as plugin.ld linked it, 32-byte (cache-line) aligned
```

Entry points are offsets into the image with the Thumb bit set, as the ELF symbol carries them, so the host's
function pointer is `imageBase + entry`. Strings are read in place, so the loader keeps the file resident and
copies only the image into executable SDRAM (with the L2 clean+invalidate from the #37 spike).
`plugin_blob.h` is the whole format: `deluge_plugin_blob_validate()` checks shape, CRC and that every offset
lands inside the file; `_bind_fx()` / `_bind_source()` then fill in the ordinary descriptor the rest of the
firmware already consumes. Both are freestanding C, so the offline tools and the firmware loader parse a blob
with the same code.

Build one:

```
src/deluge/plugin/tools/pack_dlp.py --all --out build/plugins        # every built-in
src/deluge/plugin/tools/pack_dlp.py Tape --out /Volumes/DELUGE/PLUGINS/tape.dlp
```

With the Deluge connected the card need not come out at all:

```
DBT_NO_SYNC=1 ./dbt exec 'python3 src/deluge/plugin/tools/push_dlp.py build/plugins/*.dlp'
```

which writes them into `PLUGINS/` over the firmware's sysex file protocol and reads each back to
check it arrived intact. They are picked up by the next boot.

The packer takes the plugin's names, tables and sizes from the *firmware's own* `builtin_fx.h` descriptors
(via `dump_builtin_descriptors`, where each entry-point symbol name is `static_assert`ed to be the function the
descriptor points at), re-checks every `sizeof` by compiling a `_Static_assert` for the target, links the kernel
with `plugin.ld`, refuses any import or leftover relocation, and then reads the finished file back through
`read_dlp` - i.e. through `plugin_blob.h` - and diffs it field by field against the descriptor it started from.
`--self-test` additionally corrupts each blob (CRC, magic, format version, ABI version, kind, truncation, a
name offset past the end, an out-of-range and a non-Thumb entry point) and requires the parser to reject each
for the right reason. `check_freestanding.sh` runs all of that after its per-kernel checks.

## Loading one (tier 2)

Drop a `.dlp` in `PLUGINS/` on the card. At boot - after the settings files are read, before the first song -
`loadPluginsFromCard()` reads each one into SDRAM, validates it, and, if it names a plugin this firmware has
built in, **replaces that built-in for the rest of the boot**: the file's descriptor becomes the one menus, XML
and the audio engine read, and its code runs from SDRAM. The image is made fetchable as code with the #37
spike's rule (clean D + L2 by range, invalidate I and the branch predictor); the file stays resident because the
descriptor's names point into it.

A blob that is damaged, built against another ABI version, or names a plugin this firmware does not have is
skipped and the built-in stays: what is on the card can never take a plugin away. Every outcome is recorded in a
fixed-size `PluginLoadRecord` (file, plugin name, status, how far it got, where the code landed) that survives
for the run, so a load can be inspected with a debugger - or the emulator's `xp` - when there is no UI for it
yet. The per-file `stage` is written *before* each step, so if a plugin faults the last record says which file
and which step.

Each loaded plugin is also **self-checked at boot**: one fixed block is rendered through it and through the
built-in it replaced, and both checksums go in the record. Equal means the blob is bit-identical to the built-in
over that block - the cheapest honest answer to "is the code on the card really the code I built?", and the
first call into the blob happens at boot rather than mid-song.

Replacing a built-in is all the loader does. A plugin with no built-in behind it - a new FX, a new oscillator
type - needs the registry to become dynamic, which is step 4 of the issue.

### When a plugin misbehaves

Code from the card can crash the Deluge, so the failure cases are part of the feature:

- **Settings > Plugins** lists every file the scan saw and what became of it (`Tape: loaded`,
  `x.dlp: wrong ABI`). Nothing else in the firmware tells you whether the plugin you copied on is the one making
  the sound.
- **A refusal is announced**, a few seconds after boot once the UI exists: a popup naming the file that did not
  load, or a quiet console line when everything loaded. A blob built against another `abiVersion` lands here.
- **A canary** (`PLUGINS/CANARY.TXT`, the same trick the startup song uses) names the plugin about to be called
  for the very first time and is deleted once that call returns. If the Deluge never comes back, the next boot
  finds the canary, leaves that plugin alone, says so, and clears it - so the boot loop a bad blob would otherwise
  cause heals itself, and the boot after that tries the plugin again in case it was replaced.
- **Safe boot**: holding BACK at power-on skips `PLUGINS/` entirely. The canary only covers a crash during the
  load; this covers everything else, and needs no computer. (Not SHIFT: the *bootloader* reads SHIFT at power-on
  as "install the .bin on the card", so that gesture never reaches this firmware when a firmware file is there.)
- **Fault attribution**: the loader registers each plugin's address range with the fault handler, so a fault
  inside plugin code is drawn on the pads in red (the handler used to discard the address entirely - it is not in
  the firmware's `.text`) and, once the Deluge has finished booting, the display names the plugin
  (`Error: PLUG Tape`).

Two dormant firmware bugs surfaced while testing this, both fixed on this branch: `l1_cache_operation.s` was
linked at VMA 0, so `L1_I_CacheFlushAll()` - which the loader needs - hard-faulted; and undefined-instruction
mode never had a stack pointer, so *every* undefined instruction was reported as a fault inside the fault handler
rather than where it happened (which is exactly what executing a damaged plugin looks like).

Verified in DelugEmu (2026-08-28, both reference kernels in `PLUGINS/`): both load and install, code in SDRAM,
self-checks identical to the built-ins (`0x1dec0767`, `0xc6da39af`), the menus' model strings read out of the blob
(patching "Hi-hat 2" to "LOADED!!" in the file and restamping the CRC changed what the firmware reported), a blob
with `abiVersion` bumped to 4 refused with the built-in kept, and macOS `._name.dlp` twins skipped. The failure
handling was tested with a blob whose render entry point was pointed at a deliberately undefined instruction:
the fault screen drew the address inside the plugin in red, the canary survived to the next boot, that boot
skipped the plugin and came up with `Plugin crashed, skipped: plaits_drums.dlp`, and the boot after it tried the
plugin again. The BACK gesture is the one part the emulator cannot test - it ignores the firmware's
"resend button states" request - so that needs a look on hardware.

**Param-bank policy for loaded FX: fixed at boot.** A loaded FX gets its slots in `params::kNumFxPluginParams`
the same way a built-in does - in registry order, decided once during the boot scan - rather than being assigned
dynamically as songs load. It keeps XML round-tripping by attribute name (as today), keeps `fxBankSlot()` a
plain lookup, and matches the use case: the card's plugin set changes between boots, not between songs.

## Towards tier 2 (a blob loaded from the card) - what the pilots taught

The drums (since removed from `local-fixes`) were ported with the loader in mind, and what that port taught is
what tier 2 needed:

- **Descriptors must come from data, not code.** A blob cannot carry `kPlaitsDrums` as-is: its string
  and function pointers are absolute addresses. That is what `plugin_blob.h` is: the same fields with names as
  offsets into a string table and entry points as offsets into `.text`, and a bind step that hands the host the
  descriptor it already consumes. Nothing host-side needs to change for that, because every consumer (menus,
  XML, voice allocation) already reads the descriptor rather than an enum.
- **`.rodata` ships with the blob.** A real kernel has small constant tables (GCC's `switch` tables
  here); the image is `.text` + `.rodata` copied together, and the check script now distinguishes
  PC-relative relocations (fine) from absolute ones (not).
- **Float kernels need float services.** libm is not linkable from a blob, so `exp2f` and the sine
  table are host services; anything else a future kernel needs (`sinf`, `powf`, ...) goes the same
  way, and the hard-float calling convention is part of the ABI.
- **Noise must be seeded, not shared.** A global RNG is a `.bss` variable; per-voice state seeded by
  the host keeps hits varied and the blob relocation-free.
- **Scratch is a host loan.** Kernels that need more working memory than a voice should hold ask for
  it per call (`scratchSize`) instead of keeping `static` buffers.
- Still open (fork issue #41 step 4): letting a loaded plugin register a *new* `OscType` or FX rather than only
  replacing a built-in, and giving each FX its own menu category (today they all land in Distortion).

## Adding an insert FX

1. Write `plugin/fx/<name>.h` (state struct, param indices, `reset`/`isActive`/`render` prototypes) and
   `plugin/fx/<name>.c` against `plugin_abi.h`. Run `plugin/check_freestanding.sh`.
2. Describe it in `plugin/host/builtin_fx.h`: a constexpr `DelugeFxParamInfo[]` (names, XML attribute,
   default per param) and the `DelugeFxPlugin` descriptor.
3. Append it to `kBuiltinFxPlugins` in `plugin/host/fx_plugin_bank.h` and bump
   `params::kNumFxPluginParams` in `param.h` by its param count (a `static_assert` tells you if they
   disagree).

That is all: it renders at the end of the distortion stage on synths, kits, audio clips and the song
master, its knobs appear in every Distortion menu and in the automation view, and its params save and
load by name. Nothing to touch in `param.cpp`, `menus.cpp`, `automation_view.cpp`, the l10n files or
`ModControllableAudio`.

## Source plugins

**Removed from `local-fixes` on 2026-12-10**, together with the Plaits drums, its only user. The loader now
refuses a source blob. What follows is how it worked; the code is commit `82b9c2dc8` (merged into `local-fixes`
as `2c91a8345`), on top of `plaits-drum-models`.

A source plugin is one oscillator type with a list of **models** and up to three **macros**. The
Deluge shows the models as the `Osc* drum model` menu and saves the choice by the model's
`fileName` (`<osc1 type="drum" drumModel="808kick">`); the macros ride on the source's otherwise
unused patched params (pulse width, wave index, carrier feedback) so they are automatable and
patchable for free, and the menu items take their names from the plugin's per-model macro table
(a kick's third macro reads Drive, a snare's Snappy, a hi-hat's Noise). Nothing in the l10n files
names a model.

Per unison part the host allocates `voiceStateSize` bytes behind a `SourcePluginVoice` header
from the audio heap, exactly as it does a `DxVoice`. `Voice::renderBasicSource` converts the
patcher's final values to q31 macros, hands the note's phase increment over unchanged (q32 cycles
per sample is the kernel's pitch unit) and mixes the returned mono q31 block into the osc buffer
like a basic oscillator.

## Reference plugins

`source/plaits_drums.c` was the source-plugin pilot (removed from `local-fixes` on 2026-12-10; see
[Source plugins](#source-plugins)): the six Plaits drum models moved from `dsp/drums/` (C++) to plain C,
bit-exact against the C++ they replaced (native harness, all six models, 96 000 random blocks, 0 mismatches).
8.9 KB of position-independent Thumb-2 plus 36 bytes of `.rodata` as a blob.

No insert FX is registered on `local-fixes`. The reference FX kernel, tape saturation
(`fx/tape_saturation.c`), lives on `feature/plugin-architecture`; the FX plumbing here (param bank,
menus, automation, loader slots) is dormant with `params::kNumFxPluginParams = 0` until one is added.
