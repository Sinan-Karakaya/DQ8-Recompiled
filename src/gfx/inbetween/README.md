# In-between pictures

DQ8 draws 30 frames a second in the field and 60 in some menus. This shows
pictures of the moments in between, at any rate, without the game noticing.

The game sends its scene as one VIF1 chain a frame. A graphics tap gathers the
chain and what comes before it, two consecutive chains are matched, and a copy
of the newer one with blended values goes to graphics hardware of its own: a
second VIF1, VU1, GS and renderer. Every picture is therefore drawn in full, with
the game's own effects, rather than warped from finished images.

The second set starts as a copy of the game's own and then gets every frame, also
those without pictures in between: the game sends its font once and uses it for
hours. Where that is not possible, as during a movie, it starts from a new copy
afterwards.

The game copies each finished scene to the buffer on screen, and the next scene
may still use that copy. So the second set makes it once for each frame of the
game, however many pictures there are, and shows them from the buffer they are
drawn in.

The game runs the same code at the same moments whatever the setting is: its
VBlanks, timers, physics, input and sound never depend on a picture. The game
already puts a finished scene on screen while it describes the next one, so
nothing has to be held back a frame. Pictures only come later by the time it
takes to have them ready, 1 to 33 ms, which adapts.

| File | Responsibility |
| --- | --- |
| `guest_frame` | Gathers what the game sends for one frame, and keeps it in a file |
| `gif_packet` | Reads GIF packets, as far as a display list is looked into |
| `display_list` | Takes a VIF1 chain apart, and knows where in guest memory each piece lives |
| `display_list_blend` | Matches two chains and blends the newer one |
| `display_list_merge` | Puts back into the newer chain what only the older one drew |
| `scene_copy` | Finds the buffer the game copied to the screen |
| `src/runtime/frame_timeline` | Which moments to draw and when each is due |
| `src/runtime/frame_interpolator` | The threads: draws the pictures and shows all of them on time |
| `src/runtime/frame_replica` | Plays a gathered frame on the second set of graphics hardware |
| `src/runtime/frame_recorder` | Records frames for `dq8-inbetween-check` |

## What is blended

- The camera, as a rigid motion; objects, as motion with their size kept; bones,
  lights, colours, fog, opacity and a few texture phases, as plain values.
- Positions, colours and texture coordinates in the GS packets the game writes
  itself: text, menus, particles and screen effects. The rectangles a layer is
  wiped in and out with, too.

Things that look alike are told apart by their model matrix, and lights by the
object they shine on. A figure is drawn into a layer: a rectangle of that is
wiped before, and copied to the picture after. All layers are wiped and copied
alike, so they are told apart last, by what was drawn into them.

An object that leaves the screen is missing from the newer frame, so it is put
back in until the step ends. A figure leaves piece by piece. Such a piece goes on
with the one next to it, or as it went before if there is none, and what stood
still stays where it is.

Anything else that differs is drawn as it is in the newer frame. So is whatever
moves further than an object plausibly does in one frame, and an animated
sprite's texture coordinates when they jump to another picture. Between two
camera angles there are no pictures in between at all, and movies play as they
are.

This still changes once a frame of the game:

- effects that build on the scene shown last, such as the after-images in battle;
- how many lights shine on an object, and textures the game draws anew, such as
  the flicker of a flame;
- text, effects and objects that are new. They appear at the start of a step.

The limits are constants at the top of `display_list_blend.cpp`, and
`tools/gsdump/inbetween_tests.cpp` has a case for each rule. They came from
recordings of real scenes. Before changing one, look at what it does to such a
recording:

```sh
DQ8_FRAME_RECORD=/tmp/walk.frames DQ8_FRAME_RECORD_TICKS=11000:11600 ./build/game/src/runtime/dq8 …
./build/game/tools/runtime/dq8-inbetween-check /tmp/walk.frames --out=/tmp/walk --at=0.5
```

The check draws each pair of frames at both ends, where the result must match
what the game drew, and writes the moments in between for you to look at. A
recording also has a copy of the game's own graphics hardware every 30 frames,
and "game off" is how far a plain replay is from that. Recordings hold game data:
keep them out of the repository.

## Settings

The Display page's **Frame rate** is saved as `frame_rate`. For one run,
`DQ8_FRAME_RATE` takes `original`, `display`, `unlimited` or a number.

With VSYNC the display's own rate is the most, and on macOS it always is.

If the computer cannot draw them all in time, there are fewer pictures and the
game keeps its speed. The setting is only what the rate climbs to: it starts with
the game's own pictures and draws one step at the next higher rate. If that holds
up neither the step nor the one after it, the rate stays and the next one is
tried. If it does, each further try waits longer, up to 30 seconds, or until the
scene takes the GPU a good deal less. When a rate that used to fit no longer
does, it settles for as many as were drawn; a single hitch does not count.
`tools/gsdump/frame_timeline_tests.cpp` plays all of this through with GPUs of
different speeds.

`DQ8_FRAME_RATE_STATS=1` prints a line every two seconds, and `2` also when each
picture was shown:

| Value | Meaning |
| --- | --- |
| `own`, `extra` | Pictures shown: the game's, and those in between |
| `frames`, `late` | Frames the game sent, and how many of them were behind its own clock |
| `still`, `cuts` | Steps in which nothing moved, or the camera changed |
| `starts` | Times the second set started from a copy of the game's |
| `dropped`, `skipped` | Pictures that missed their time, and those there was no time to draw |
| `aim`, `delay` | The rate it is at now, and how long after a VBlank a finished scene is shown |
| `ms a picture` | How long one keeps the GPU from the next |
