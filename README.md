# NablaOnNem
Restores the BIO2/BI2A RGB lights in SDVX7 (KFC7) when it runs in Valkyrie mode with the "Force BIO2 (KFC) IO in Valkyrie mode" patch.


<img height="300" alt="image" src="https://github.com/dumcatt/NablaOnNem/blob/main/Viewer/preview.gif?raw=true" />

KFC7 still renders the Valkyrie LED frames in that mode, but it no longer has the code that fed the BI2A RGB zones. NablaOnNem averages each Valkyrie strip and passes the colours to the game's own BI2A LED output on the game's IO thread. It calls no spice functions, so it works with real IO (libacio) as well as with emulated IO.

## Game updates
NablaOnNem doesn't use fixed addresses. At startup it finds the code it needs in whatever `soundvoltex.dll` is loaded, using data that stays stable between builds: RTTI class names, the bmio `std::function` thunks, the `libacio` import and the unwind table. The log lists what it found:
```
resolver: BI2A RGB output vtable   rva 0x987ca8
...
Resolved in 94 ms
```
Tested on `0x694cd6fa` (KFC7) and `0x6adae954` (update). If a future build changes the LED code itself, the log says which piece wasn't found and the lights stay off. It won't hook anything it doesn't recognise.

The Force BIO2 patch has to match the build too. On both builds it's the same 2-byte change, `87 05` → `A7 0C`:

| Build | File offset in `soundvoltex.dll` |
|---|---|
| `0x694cd6fa` | 5792309 (`0x586235`) |
| `0x6adae954` | 6291109 (`0x5FFEA5`) |

## Usage
Copy `build\nablaonnem.dll` next to `spice64.exe`:
```
spice64.exe -k nablaonnem.dll
```
On first run it writes `nablaonnem.ini` (mapping) in the game's working folder and logs to `nablaonnem.log`.

## Configuration
Same layout as [spice-sdvxio](https://github.com/russelg/bemanitools/blob/spice-sdvxio/doc/sdvxhook/spice-sdvxio.md), but each Valkyrie strip takes **one** value per RGB output instead of three `_r/_g/_b_pin` lines.

```ini
leds.left_wing_avg=0          # = spice-sdvxio left_wing_avg_r/g/b_pin=0/1/2
leds.control_panel_avg=controller
leds.woofer_avg=woofer
leds.v_unit_avg=wing_left_low
leds.title_avg=-1
brightness=100
refresh_ms=1000
```

| Output | Name | spice-sdvxio pins | BI2A light |
|---|---|---|---|
| 0 | `wing_left_up` | 0 1 2 | wing upper |
| 1 | `wing_right_up` | 3 4 5 | wing upper |
| 2 | `wing_left_low` | 6 7 8 | wing lower |
| 3 | `wing_right_low` | 9 10 11 | wing lower |
| 4 | `woofer` | 12 13 14 | woofer |
| 5 | `controller` | 15 16 17 | controller |
| 6 | `generator` | 18 19 | generator |

- Strips: `title_avg`, `upper_left_speaker_avg`, `upper_right_speaker_avg`, `left_wing_avg`, `right_wing_avg`, `control_panel_avg`, `lower_left_speaker_avg`, `lower_right_speaker_avg`, `woofer_avg`, `v_unit_avg`.
- Instead of a whole-strip average (`_avg`), a key can name single LEDs or a range of a strip: `leds.left_wing[last]=wing_left_up`, `leds.left_wing[0]=wing_left_low`, `leds.v_unit[40-last]=generator`. Indices start at 0; `last` or negative numbers count from the end (`[-1]` = last). Strip lengths: title 74, each speaker 12, each wing 56, control_panel 94, woofer 14, v_unit 86.
- Several outputs per strip are allowed, separated by spaces: `leds.left_wing_avg=0 2`.
- `-1` or an empty value means off.
- On BIO2 the left and right wings are one light, so `wing_left_*` and `wing_right_*` land on the same zone. If several strips feed one light, the brightest value per channel wins.
- `brightness` scales all colours (0–100 %). `refresh_ms` resends unchanged colours this often (0 = only on change).
- `pop_always_on`, `title_left_always_on`, `title_right_always_on` (default `1`) keep the POP and title lamps switched on. Set to `0` to leave them to the game. Configs from older builds that don't have these keys get the defaults.
- The IC card reader LED from spice-sdvxio isn't part of the Valkyrie frame, so it isn't mapped here.

## Probe
`build\nablaonnem_probe.dll` is the diagnostic build used to find all this. It still uses fixed KFC7 (`0x694cd6fa`) addresses. It only observes, and logs to `nablaonnem_probe.log`. Load one DLL or the other, not both.

## Build
`build.bat` (VS 2026 Build Tools, x64) builds both DLLs.


###### obligatory AI slop code warning