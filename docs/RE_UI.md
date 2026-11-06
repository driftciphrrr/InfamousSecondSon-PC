# inFAMOUS UI reverse engineering notes (CUSA00004 EU eboot, 2026-11-01)

Addresses are eboot vaddrs with base 0 (runtime = module base + vaddr). Earlier notes said the
movie manager offsets match CUSA00223; UI offsets here are verified on CUSA00004 only and every
hook checks bytes before patching.

## Tools (`tools/re/`)
- `self2elf.py eboot.bin eboot.elf` — fake-SELF to a plain x86-64 ELF Ghidra loads (ET_EXEC, only
  the three PT_LOAD segments kept; file offset = vaddr + 0x4000). SELF file offset = vaddr + 0x6f30.
- `ghidra/run_ghidra.cmd` — headless import + analysis (~7 min, JDK 27). `ghidra/dump.cmd X.java args`
  runs a post-script read-only: `Decomp.java out addr..`, `Xrefs.java`, `DumpStrRefs.java`,
  `FindDisp.java out lo hi disp..` (functions using all listed displacements).
- `langtab.py lang_english_text.xpps` — dumps `hash id` pairs (`langhash.txt`).
- `refl.py` — reflection field/method table scan (see below).

## Text
`art/cache/lang_*_text.xpps` (KCAP pack, data at 0x208): records `{u64 hash, u64 ptr, 0, 0}`, ptr ->
`"u_id\0Text\0"`. Ids are hashed with an unknown 64-bit hash (not FNV/CRC64/xxh64/murmur64A);
prefix-sharing ids share high bits. Code never contains the ids; UI scripts hold the hashes.

## UI = sprig script data
`art/cache/core_common.sprig.xpps` holds the menus as bytecode (4-byte words): `0108 0800 <u64>` pushes
a 64-bit constant, `8b00.. <u64>` a pointer, `0718 0108 <n>` calls import slot n (0x18 apart).
Options page (data off 0x81277c): category rows (slot 0x218, one text hash), enum rows (slot 0x248,
label hash + pointer to `{u64 values*, u64 count, u64 7}` with value text hashes), slider rows
(slot 0x260, two hashes). Pause panels, map waypoint prompts, purchase prompt hashes are in the
same file (0x604d54.., 0x6112d4, 0x740ffc).

## Reflection tables (RELRO 0xcc8000-0xda0000)
0x60-byte entries: `+0 method fn (or 0)`, `+8 field offset`, `+0x40 name ptr`, `+0x48 sig ptr`,
`+0x50 u64 name hash`, `+0x58 type`. Kind name tables: 0xdac288 (`MENU`), 0xdae298 (`CMenu`);
kind of an object = `vtable[+0x28](obj)` (MENU = 0x2b). Object name hash = `*(*(obj+0x28)+0x18)`.
Objects of a kind: `FUN_001bc790(&DAT_07f111e0, kind)` -> list linked through obj+0x88.

## CMenu (vtable 0xcdfc10, ctor FUN_0027d730; only one vtable, no subclasses)
| offset | meaning |
|---|---|
| +0x5c0 | joystick thunk (`vt[0](thr, joy, mask)` pressed, `vt[0x10]` consume, `vt[0x60]` active) |
| +0x5d8 / +0x5e0 | items: sorted array of `{i64 key, obj* item}` (16 B), count |
| +0x5f0 / +0x5f8 | actions: `{i32 type, u32 mask, i64 from_id, i64 to_or_value}` (24 B), count |
| +0x608 | focused item key (-1 none) |
| +0x610 | joy id; +0x614 last stick direction bits |
| +0x618 | IS_PAUSE_MENU (bool) |
| +0x628 / +0x630 | menu stack link / focus target |
| +0x638 / +0x640 | nav OK / fail sound |
| +0x648 | frozen count (input ignored while > 0) |

Functions:
- `FUN_0027f060(menu)` vtable slot 0x280: per-frame input. Matches actions whose from_id is -1 or the
  focused key against pressed buttons / stick edges. type 0 = navigate (`FUN_0027e4d0(menu, to)` +
  OK sound), type 1 = fail sound, type 2/3 = script event 0x1c171790263761f2 (value, id).
- `FUN_0027e4d0(menu, key)`: set focus. Clears old item +0x348, sets new, `FUN_0027d380(item,0)`
  (state change), fires event 0x70a7f652bed31e7c (old, new) to the script.
- `FUN_0027d6b0(obj)`: a state test on CUi state objects. NOT safe on a menu: calling it with
  the pause menu crashed (11-01).
- The pause screen and Options menus have NO items (log 11-01): only type-3 actions (button
  masks = Orbis pad bits: 0x10 up, 0x40 down, 0x100/0x200 L2/R2, 0x400/0x800 L1/R1, 0x1000
  triangle, 0x100000 touchpad). Their lists are run by the script; menu names: pause
  0x0db7e58f9dc7b9e7, Options(?) 0xafd29c6e627df6f4.
- `DAT_01d1f800`: the top (focused) menu. `FUN_0027d890` push, `FUN_0027d980` pop.
- UI rect: CUi +0x214..+0x220 = left, top, right, bottom floats (SET_RECT `FUN_00538990`; from data
  center +0xb8 ± size +0x90 * 0.5 in `FUN_005384c0`). Coordinate space still to be calibrated.
- Item focus flag +0x348; item parent menu +0x350; parent object +0x38.

## Script VM (FUN_001aeae0, opcode switch table 0x99a528, 0xaf cases)
4-byte instruction words, byte 0 = opcode; VM state: +0x20 pc, +0x40 stack top, +0x78 frame.
- `0x01 n align` push n literal bytes (aligned). `0x21 n` reserve n stack bytes, `0x20 n` pop n.
- `0x07 size depth 0 | imm32` load variable: frame walked `depth` times through +0x10, copy `size`
  bytes from `frame->vars(+0x48) + imm32` to the stack. The Options rows load 24-byte function
  values from module variables 0x218/0x230/0x248/0x260 this way, then:
- `0x24 n` call the function value at stack - 0x18; `0x1d` call a method by name hash (lookup
  FUN_004cf4a0(obj+0x20, hash, 0x11)).
- Link chunks at the end of a pack: `CID ` {u64 offset, u64 class hash}, `PLPS` {u64 offset,
  u64 class hash, u64 name hash} (symbol sites to resolve).

## Symbols and text
- `FUN_0044a510(&DAT_07d4bea8, scope, hash, flags)`: the global symbol lookup (hash table of every
  loaded pack object by name hash: buckets at +0x4e0, count +0x4d8, bucket = (hi^lo) % count,
  entries {u32 fold, u32, u64 hash, ptr, next}). Text boxes resolve their text id (data +0xc0)
  through it into +0x258 (FUN_005384c0). Hooking it can give new text ids our own strings.
- Lang packs are loaded by name `lang_%s_%s%s.xpp` (FUN_005ea620; kind 7 = text).
- 11-01 run: the Options row index is not in the CMenu, its data or its parents: it lives in the
  page script's frame variables.
- The Options page script that runs in the open world is the copy in `world_seaport.xpps`
  (CUSA00223 run 11-01: running code = file 0x460fe4 + (pc - code start); 85% of words equal,
  the rest relocated pointers). `world_village.xpps` has another copy; `core_common` an older
  one (its Options rows use module slots 0x218.., the world copy 0x220..0x268).

## Options page builder (trace 11-01, CUSA00223 world_seaport copy)
- Builder fn: runtime 0x215631380..0x215631fc0 (world_seaport.xpps file 0x461364..0x461fa4),
  entered as a callback (no script caller). Module env (closure frame) 0x20082b0f0 in that run.
- Function value = 24 bytes {u64 code ptr, u64 0, u64 env}; module vars at env-frame +0x48.
- Row calls: `op01 push label hash` [+ `op01 push 2nd hash` | `op8b/op8a push values`], `op21 18`,
  `op07 18 01 08 <slot>` (load helper), `op0d 16`, `op24 18` (call), `op20 <args>` (pop).
  Slots: 0x220 category header (helper 0x215632990), 0x238 (0x215632adc), 0x250 enum row
  (0x215632c00, label + values), 0x268 slider row (0x215632d40, label + key hash).
- Rows end at 0x215631d64; then an item loop (0x215631db8..0x215631e68), helper slot 0x148,
  layout maths, slot 0x2c8, return `op26` at 0x215631fbc.
- Prologue `op08`, args/locals `op03/05/06`, return `op26`. Jumps `op28`/`op29-2b`/`op2c`:
  target = pc + s16 at +2. Lengths: 01 = align(pc+4, b2) + b1 then align 4; 08 = align8(pc+4)+12;
  0b, 8b = align8(pc+4)+8; 1b, 1e, 9b = align8(pc+4)+16; 14/15 = align8(pc+12)+24;
  0e/0f/10 = align8(pc+8)+16; 94 = pc+16; 03/05/06/07 = 8; most others 4.

## Options page selection (trace 11-06, all VMs after arrow keys)
Offsets from the builder's start 0x215631380; module env 0x20082b0f0, variables at env + 0x48.
- Slot 0xd0 = the page's lines (array object, headings included), slot 0xd8 = selected line (s32).
- Down handler +0x1150 (0x2156324d0), Up handler +0x12c4 (0x215632644), each on its own VM: slot 0x148
  (+0xc84, 0x215632004) with false takes the highlight off items[d8] (method 0x8adc5808), then
  `op07 d8; op01 1 (literal at +0x11d8); op33; op06 d8`, wrap by the array's size (op8c, op57), repeat
  while item method 0xfc10fb96 (selectable) says no, slot 0x148 with true, var 0xfc = 1, slot 0x1a8
  (+0xf54, 0x2156322d4: scrolling and the rest).
- So writing the literal makes one press move any distance, all of the page's own work included.
- PC rows draw their value only on the selected line, cause not looked at (the script sets colours in
  0x218e9435c).
