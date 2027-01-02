# Holding a game for the program that started it (`--inspect`)

A launcher can let the player pause, click a thing in the picture and try another look for it. The
game does three things for that: it waits, it says what is at a point, and it shows a `remix.json`.

`--inspect <folder>` switches it on. Without the option nothing of it runs.

## What it cannot do

- It opens no socket and no port. Only the program that started the game has the two ends it talks
  over: standard input and standard output.
- It reads out no guest memory and writes none. An answer names a drawn thing, never an address.
- It touches two files, both in the given folder: `remix.json` is read, `picture.png` is written.
- It never holds a game that is played with others.
- A held game goes on when the other side closes standard input, also when it crashed.

This is an exception to two rules in `docs/REMIX_ABI.md`, that a look comes only from an enabled
package and that player builds have no pause control. It is limited to the program that started the
game, and a look tried this way is gone when the game ends. To keep one, it is installed as a package.

## Requests, one per line

| Line | What happens |
| --- | --- |
| `hold` | One more frame runs, then the game waits. Answers `held`, then `picture`. |
| `at <x> <y>` | What is at this point, both from 0 to 1. Answers `thing`. |
| `look` | Shows `<folder>/remix.json`. Answers `look` and `picture`, or `look-refused`. |
| `plain` | Shows the game without a look. Answers `look` and `picture`. |
| `picture` | Writes `picture.png`. Answers `picture`. |
| `go` | The game goes on. Answers `going`. |

All but `hold` and `go` are refused while the game is not held.

## Answers

Lines that start with `@inspect ` and then have one JSON object. Everything else on standard output
is the game's own and not part of this.

```
@inspect {"event":"hello","version":1}
@inspect {"event":"held"}
@inspect {"event":"picture","size":[1024,896]}
@inspect {"event":"thing","kind":"sprite","target":"oam/hash/00c0ffee00c0ffee","palette":5,"color":"#0000f8","box":[50,40,8,8],"whole":[50,40,16,24],"frame":[256,224]}
@inspect {"event":"thing","kind":"layer","target":"bg/0","layer":0,"color":"#f80000","frame":[256,224]}
@inspect {"event":"thing","kind":"none"}
@inspect {"event":"look-refused","why":"..."}
@inspect {"event":"refused","why":"the game is not held"}
@inspect {"event":"going"}
```

`target` is what an override in `remix.json` uses as `target_path`. It names one shape, so another pose
of a figure has another one; `oam/*_pal5` names every sprite in these colors. `box` is the sprite and
`whole` also has the sprites of the same palette that touch it, which usually is the figure. Both are in
pixels of `frame`, the game's own picture and not the size of `picture.png`. The point is looked up in the
picture without a look, so an answer does not change with the look that is shown.
