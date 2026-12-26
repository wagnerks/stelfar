# Code patched while it runs

`hotPatchModule/` puts rebuilt code into the running program, at the start of a frame, with no restart: an edit to a
`.cpp` of the application or of the engine is tried in the world as it is. It reworks blink's linker
(github.com/crosire/blink, `hotPatchModule/LICENSE-blink.md`) to work inside the program itself.

- **What it needs.** MSVC x64 on Windows; the program linked with `/MAP` beside its executable (`<exe>.map`) and its PDB,
  incremental or not; and `EngineConfig::hotPatchBuild`, the command that rebuilds the application's libraries -- not
  its executable, which is in use (the game: `cmake --build ... --target LitterallyGame`, `src/runtime/main.cpp`).
- **How it is asked.** The bridge command `hotPatch`: `{"build": true}` builds and patches, `{"scan": true}` patches in
  what something else rebuilt, `{"watch": true}` patches whenever object files are rewritten, `{}` says where it is and
  what the last request came to (`{"find": "part of a name"}`: the functions given new code with that in their names).
  In the program itself: the action `hot_patch` (Ctrl+Alt+F11 unless the controls' file says otherwise), or the debug
  window "Hot patch".
- **What it does.** The object files newer than the program (by the PDB's list of them) are read and linked into memory
  within 2 GB of the program: each of their functions compared with the program's of its name (the bytes, and where
  each relocation leads), those the same left as they are, the rest given their new code -- the old one made to jump to
  it, and the older patches' too. A static the program has (writable data, a function's local static and its guard) is
  the program's, so its value goes on; a new one is the patch's own, its initialiser run once; a constant (read-only
  data) is the patch's own copy, so a changed one is seen. A guard of a function's statics goes with the static it
  guards, found in the code the program makes that static with, not by its name: the compiler numbers them by its own
  count, so a static added before another renumbers that one's guard, and by name the new static came out made already
  and the old one made again over itself. That code is the static's own function where the program has it on its own,
  else the program's of each function the patch makes it in: one object file inlines a template function where another
  calls it (a system's type number, `ecss::SystemTypeCounter::type<T>`, made inside `getSystem<T>` in one and by a call
  in the program's). Not found there, an inline or template function's guard, one name in every object file, is the
  program's of that name; a static of one file's own function, or one the program makes with no guard (a constant),
  is refused aloud, since a guard of the patch's own would make it again over what the program holds (a type number
  given anew: every `getSystem<T>`, the program's too, found nothing). Exceptions are thrown and caught across old and
  new code. The jumps are written with every other thread held and none at the start of a function to change (else it
  tries again the next frame).
- **An object file compiled elsewhere.** The compiler names a file's anonymous namespace by where the file lay
  (`?A0x` and eight digits, one name a file), and a compiler's cache shared by several checkouts hands one what another
  compiled: the program may have a file's statics under one name and its rebuilt object file bring them under another. So
  an object file is read with that name made the program's of the same file (from the map; where the program has none,
  the file's first patch's), in its symbols and in its data, where a type's name says which type it is: whichever
  checkout compiled them, the statics are the program's, and a type of the anonymous namespace thrown by new code is
  caught by the old. Not reached are the names too long for the compiler, which it writes as a digest of the whole
  (`??@...@`; in the game 20, all of them functions): such a function counts as new, and the program's of that name
  runs on where unchanged code calls it.
- **When it crashes.** A patch is logged before it goes in, with the functions it gives new code to, so a crash report's
  last lines say what came with it; the report's stack names a patch's functions (`hot patch!<function>+0x..`) and walks
  on through them by their unwind data (`LogsModule::CrashReport::nameCode`).
- **What it cannot do (a restart).** A type whose layout changed (members added, taken out or moved, a virtual function
  added): the objects already made keep the old one. A new `thread_local`. A new source file (the PDB does not have it).
  A function of under 5 bytes with no padding before it stays as it was, said in a warning.
- **Measured on the game**: opening the program the first time about 1 s (its 200 MB map read); linking 25-110 ms;
  putting it in 100-150 ms, the frame held for that. The build itself is the most of it: 10-25 s for one of the game's
  bigger files.

`engine_tests` patches itself (`tests/engine/HotPatchTests.cpp`): `tests/engine/hotPatch/Subject.cpp` built in as
version 1 and on its own as 2 to 5, put in while another thread calls it; 3 and 5 from a copy in another folder, so that
an object file with another name for its anonymous namespace is always among them, whatever the compiler's cache holds.
