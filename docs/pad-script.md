# Pad scripts

A pad script feeds timed controller input to the title, for repeatable unattended runs. Set
`GULFSTREAM_PAD_SCRIPT=<file>` before starting `xlaunch`. While a script is active the virtual pad is driven by the
script alone; `GULFSTREAM_INPUT_HOST=1` also merges the real controllers and keyboard/mouse.

## Format

One command per line; `#` starts a comment. Times are in seconds (decimals allowed).

| Command | Meaning |
|---|---|
| `at <t> <action>` | run the action `t` seconds after the start of the process (or of the current segment) |
| `every <period> from <t0> to <t1> <action>` | repeat the action (expanded when the script is read) |
| `after "<text>" [timeout <s> [quit]]` | start a new segment: the following lines count their times from the moment `<text>` appears in the log; on timeout go on (or quit) |

Actions:

| Action | Meaning |
|---|---|
| `press <button> [<button> ...]` / `release <button> [...]` / `release all` | hold or let go of buttons |
| `tap <button> [<seconds>]` | press, release after 0.1 s (or `<seconds>`) |
| `hold <button> <seconds>` | press for the given time |
| `stick left\|right <x> <y> [for <seconds>]` | deflect a stick, `x` and `y` in -1..1 (up is +y); without `for` it stays |
| `trigger left\|right <value> [for <seconds>]` | 0..1 |
| `log <text>` | write a line `pad script: <text>` into the log |
| `quit [hard]` | end the process (normally, so the modules write their counters; `hard`: at once) |

Buttons: `a b x y lb rb lt rt ls rs menu view dpad_up dpad_down dpad_left dpad_right` (or `up down left right`),
and the full deflections `left_up left_down left_left left_right right_up right_down right_left right_right`.

## Example

```
# Confirm whatever asks for it during the first minute, then turn the camera slowly.
every 2 from 6 to 60 tap a 0.15
at 62 release all
at 65 stick right 0.33 0 for 120
at 190 quit
```
