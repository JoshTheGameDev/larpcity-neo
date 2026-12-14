# Neo controls

The AMD and NVIDIA editions share this layout. To check which layout is active, open **F10 → Controls**. **Neo (built-in)** means Neo is using the defaults below. The Controls page is read-only.

[Input modes](#input-modes) · [Stick prompts](#stick-prompts) · [Default bindings](#default-bindings) · [Driving and flight](#driving-and-flight) · [Shortcuts](#shortcuts) · [Custom bindings](#custom-bindings) · [Key names](#key-names) · [Features](FEATURES.md)

## Input modes

In **LarpNeo.exe**, open **Play → Input**. The launcher remembers your choice in `launcher.ini`. You can also select a mode for one start.

| Choice | What to expect | One start |
| --- | --- | --- |
| Automatic (initial choice) | Controller activity takes priority. Keyboard mapping resumes about 300 ms after the last controller input. | `LarpNeo.exe --play --input auto` |
| Controller (middle option) | Uses controller prompts and leaves the pointer free. Custom mouse and keyboard bindings are disabled. | `LarpNeo.exe --play --input pad` |
| Keyboard + mouse | Requests key labels, direct mouse look and keyboard driving. A connected controller can still send input. | `LarpNeo.exe --play --input kbm` |

Automatic chooses the prompt style at startup. Connect the controller before starting if you want controller symbols. Switching devices mid-session can leave the original symbols on screen.

In the launcher, **Tab** and **Shift + Tab** move between controls. **Ctrl + Tab** and **Ctrl + Shift + Tab** change pages. Use the arrows to change a selection and **Enter** or **Space** to activate a button. **F4** opens or closes a drop-down list. **Esc** cancels the open selection.

## Stick prompts

**An arrow means tilt the stick. A click means press it inward like a button.** LS or L is the left stick, RS or R the right. L3 and R3 mean the respective clicks. The letter inside a stick icon identifies the stick. A separate keyboard keycap marked **R** means the R key.

For mouse gestures, first click inside the window to capture the mouse or press **F6**. The map and the F10 panel use their own controls.

| Prompt | Controller | Built-in keyboard and mouse |
| --- | --- | --- |
| Move LS | Tilt the left stick | **W A S D**. Combine adjacent keys for diagonals. |
| Click or hold LS / L3 | Press the left stick inward | Tap or hold **Shift** |
| Move RS briefly | Tilt the right stick | With direct mouse look active, hold **Alt** and move the mouse |
| Click or hold RS / R3 | Press the right stick inward | Press or hold the **middle mouse button**. Scrolling is a separate input. |
| Click both sticks | Press both inward together | **Shift + middle mouse button**. The optional single-key binding is `focus`. |
| Hold a direction or trace a circle | Tilt and hold or rotate the stick | Hold **Mouse4** for LS or **Mouse5** for RS. Move the mouse to place the stick, then keep holding. Release to center it. |

**Example — D + R ←**. Hold **D** to keep LS right. While holding D, hold **Mouse5** and move the mouse left. Keep Mouse5 down to maintain RS left, then release both when the prompt ends. On a controller, tilt the two sticks away from one another. For a brief movement, **Alt** plus a leftward mouse movement also works with direct mouse look.

For two independent drags, place one stick first and keep its button down. Hold the other button and move the mouse again. The most recently pressed button controls which stick moves. The first keeps its position. Start the drags one at a time.

No side buttons? Use the [keyboard example](#custom-bindings) to add **I J K L** for RS or bind the drag to a keyboard key. The built-in layout leaves all four RS direction keys unbound.

## Default bindings

These are the ordinary controller equivalents. A menu, map, radial selector or vehicle can take over a key. Match the **controller symbol** when a label in `controls.ini` seems surprising. For example, `crouch` sends LS click, `sprint` sends A and `jump` sends X.

| Input or controller symbol | Built-in keyboard and mouse |
| --- | --- |
| Move / walk slowly | **W A S D** / hold **G** while moving |
| Look around | Move the captured mouse |
| A / confirm | **Space** or **Enter** |
| B / back | **Ctrl**, **C** or **Backspace** |
| X / Y | **R** / **F** |
| Left / right shoulder (LB / RB) | **Tab** / **Q** |
| Left / right trigger (LT / RT) | **Z** / **X**. Right / left mouse buttons also supply these inputs where the current context allows. |
| D-pad up / down | **↑** or **T** / **↓** or **V** |
| D-pad left | **←** |
| D-pad right / interact | **→** or **E** |
| View / Menu | **Caps Lock** / **Esc** or **P** |
| Back inside a menu | **Esc** or **Backspace** |

### Map and selectors

- **M** opens the menu and sends confirm once the menu is available, after a default 500 ms delay. In an already open menu it sends confirm immediately.
- With the map pointer active, **left-click** selects, **right-click** goes back and **middle-click** sends X. Drag with the left or middle button to pan. Scroll to zoom around the pointer. The side buttons send LB and RB.
- Hold **V** or **↓** for the camera selector. **E** sends LB on the map and while the camera selector is held. The separate `camera_cycle` setting is unavailable.
- In the on-foot radial selector, **1** and **2** send X and Y. Outside special contexts, scrolling up and down sends D-pad left and right. Where wheel zoom is available, hold the right mouse button while scrolling.

## Driving and flight

These bindings take over when Neo detects the corresponding seat. **F5** temporarily restores the ordinary controls. Press it again to restore the seat controls.

| Context | Action | Default keys |
| --- | --- | --- |
| Driving | Accelerate / brake | **W** / **S** |
| Driving | Steer left / right | **A** / **D** |
| Driving | Lean forward / back | **Shift** / **Ctrl** |
| Driving | Handbrake / horn / headlights | **Space** / **H** / **L** |
| Driving | Radio selector | **Q** or **Tab** |
| Flight | Increase / decrease throttle | **W** or **Num +** / **S** or **Num −** |
| Flight | Yaw left / right | **Q** or **Num 7** / **E** or **Num 9** |
| Flight | Pitch down / up | **I** or **Num 8** / **K** or **Num 5** |
| Flight | Roll left / right | **J** or **Num 4** / **L** or **Num 6**. **A** and **D** also work with the default movement bindings. |
| Flight | Landing gear | **G** |

While driving with a radial selector open, **W** and **S** stop supplying the triggers. In flight the mouse controls the camera by default. Set `flight_mouse = 1` to steer with mouse movement instead.

## Shortcuts

| Shortcut | Effect |
| --- | --- |
| **F5** | Switch between ordinary and seat-specific keyboard controls |
| **F6** | Capture or release the mouse |
| **[** / **]** | Decrease / increase sensitivity while the mouse is captured |
| **F7** | Toggle first-person view where supported |
| **F8** | Cycle camera auto-centering through automatic, off and on where supported |
| **F9** | Cycle the performance panel through small, medium and off |
| **F10** | Open or hide Neo settings. On a controller press **View + Menu** or **LB + RB + View**. |
| **Alt + Enter** | Switch between the previous window size and borderless full screen |

Use F5, F6, F8 and the bracket keys with keyboard and mouse enabled and F10 closed. The bracket keys and F8 change the current session. Edit `controls.ini` to keep those preferences.

| Inside F10 | Keyboard | Controller |
| --- | --- | --- |
| Move between rows | **↑** / **↓** | D-pad or LS up / down |
| Previous / next tab | **←** / **→**, **Q** / **E** or **Page Up** / **Page Down**. **Tab** advances. | D-pad or LS left / right, or LB / RB |
| Edit a supported row, then apply | **Enter**, arrows, **Enter** | A, D-pad or LS, A |
| Cancel an edit or close | **Esc** | B |

Opening F10 interrupts stick drags. Release held buttons and begin the gesture again after closing the panel.

## Custom bindings

1. Close Neo. If you already have `controls.ini` beside `options.ini`, make a backup and keep using your current `controls.ini`.
2. For a new layout, copy `controls.example.ini` from the package or the [source template](config/controls.ini) to the launcher folder as `controls.ini`. Check that the filename ends in `.ini`.
3. Change the relevant lines in the complete file. Save as plain UTF-8 text, restart and check **F10 → Controls**.

**Start with the complete template.** Neo reads the first available controls file. An explicit file selection takes priority, followed by the launcher folder and then fallback locations. A user file supplies its own profile and defaults. A nearly empty file can select the older Classic layout.

To restore the built-in layout, close Neo and rename your custom file to an unused name such as `controls.ini.bak`. Restart with no other controls file active.

**Camera setting to check after copying.** Keyboard + mouse disables auto-centering with the built-in layout. The template explicitly sets `vehicle_auto_center = 1`, which wins when copied. Set it to `0` to keep centering off.

### Example changes

Replace the corresponding lines in your copy. This example adds keyboard directions for RS, keeps Mouse5 and adds U for dragging, and gives RS click a second key.

```ini
profile = custom
vehicle_auto_center = 0
right_stick_up = I
right_stick_left = J
right_stick_down = K
right_stick_right = L
right_stick_drag = MOUSE5, U
look_behind = MOUSE3, N
```

With these edits, hold **D + J** for the two-stick example above. Alternatively, hold **D + U** and move the mouse left. Keyboard directions take effect when RS is at rest. Flight bindings and vehicle-specific keys such as **L** for headlights take priority in their own contexts.

| Preference | Built-in value and adjustment |
| --- | --- |
| `sensitivity` | `1.0`. Lower values slow mouse look. Use a decimal point. |
| `invert_y` / `wheel_invert` | Both `0`. Set either to `1` to reverse vertical mouse movement or ordinary wheel direction respectively. |
| `walk_scale` | `0.4`. Range `0.1` to `0.95`. Smaller values reduce the walking stick deflection. |
| `stick_drag_range` | `400`. Range `50` to `5000`. Smaller values need less mouse travel to reach the edge. |
| `keyboard_driving` | `1`. Use `0` to disable the driving overrides. Flight bindings are separate. |
| `vehicle_auto_center` | `1` on, `0` off, `auto` delays centering for 1.5 seconds after mouse movement. |
| `map_open_delay_ms` | `500`. Range `100` to `5000` milliseconds. |

## Key names

Use one `name = value` per line. Names are case-insensitive. The last nonempty value for the same name wins. A hash or semicolon begins a comment. Use `none` or `unbound` to clear a binding. A blank value is ignored.

- Commas list alternatives, so `walk = G, B` accepts either key. A plus sign in this guide means press together. The file does not define arbitrary key combinations.
- Movement, stick directions, drags and ordinary button bindings accept lists. Settings such as `right_stick_mouse`, `handbrake`, `menu_back`, `map_open`, `map_tags` and each trigger take the first valid key.
- Short controller names such as `ls` and `rs` also work on the left of `=`. If present, they take priority over `crouch` and `look_behind`. Use one spelling per binding.
- Keep the shortcut keys above free. Mouse3, Mouse4 and Mouse5 can fall back to RS click, LB and RB when no binding claims them.

| Group | Accepted examples |
| --- | --- |
| Letters, digits, function keys | `A` through `Z`, `0` through `9`, `F1` through `F12` |
| Mouse | `MOUSE1` / `LMB`, `MOUSE2` / `RMB`, `MOUSE3` / `MMB`, `MOUSE4` / `XBUTTON1`, `MOUSE5` / `XBUTTON2` |
| Modifiers | `SHIFT`, `CTRL`, `ALT`, or a side such as `LSHIFT`, `RCTRL`, `LALT` |
| Navigation | `UP`, `DOWN`, `LEFT`, `RIGHT`, `HOME`, `END`, `PAGEUP`, `PAGEDOWN`, `INSERT`, `DELETE` |
| Other keys | `SPACE`, `TAB`, `ENTER`, `ESC`, `BACKSPACE`, `CAPSLOCK` |
| Numeric keypad | `NUM0` through `NUM9`, `NUMADD`, `NUMSUBTRACT`, `NUMMULTIPLY`, `NUMDIVIDE`, `NUMDECIMAL` |
| Punctuation | `COMMA`, `SEMICOLON`, `PERIOD`, `SLASH`, `BACKSLASH`, `MINUS`, `EQUALS`, `QUOTE`, `GRAVE`, `LBRACKET`, `RBRACKET` |
