# mdengine

Unzip over the ModuOS folder (the one holding `userland/`, `tools/`, `include/`).
It adds new files and replaces `userland/build.sh`, which gains a `mygame)` case.

    cd userland && ./build.sh -j8

Run `mygame` inside MDW. Edit `mygame.c` to make your game; `mdengine.h` lists every function.

After editing a shader in `userland/shaders/engine/`, run
`python3 userland/shaders/engine/gen_header.py`, then build again.

Controls: WASD walk, click to capture the mouse, Tab frees it, Esc quits.
