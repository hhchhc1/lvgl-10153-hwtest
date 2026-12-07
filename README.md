# LVGL issue #10153 — hardware test

Minimal ESP-IDF project that reproduces [lvgl/lvgl#10153](https://github.com/lvgl/lvgl/issues/10153) on real hardware.
Fix proposal: [lvgl/lvgl#11131](https://github.com/lvgl/lvgl/pull/11131).

When a property is added to an `lv_style_t` **after** the style has been attached to a widget, the widget does not react to it. The cause is `LV_OBJ_STYLE_CACHE`: the per-object property bitmaps are only built when a style is attached, so properties added later are skipped during property lookup. `lv_obj_refresh_style()` is documented to update that cache (`LV_STYLE_PROP_INV` / `LV_STYLE_PROP_ANY`) but never did.

## Videos

Same operation (tapping the button twice) in both clips, recorded on the hardware below.

**Before the fix** — card 2 stays white, even though `image_recolor_opa` is set:



https://github.com/user-attachments/assets/7e15d286-e8ac-44b4-862b-3532c6bd0f16



**After the fix** — card 2 is recolored and follows the button together with the other two cards:



https://github.com/user-attachments/assets/023b1104-a713-442b-8ff6-543aaac1b2cc



The raw files are also kept in [`media/`](media).

## Hardware

- ESP32-P4 (chip rev v1.3), 16 MB flash, 32 MB PSRAM @ 200 MHz
- 7" MIPI-DSI panel, 1024x600, EK79007 controller
- Capacitive touch panel (GT911)

## Demo

Three identical white moon images, each with its own style:

1. **props before `lv_obj_add_style()`** — control, works on stock and fixed LVGL.
2. **props after `lv_obj_add_style()` + `lv_obj_refresh_style(..., LV_STYLE_PROP_ANY)`** — same `LV_PART_MAIN | LV_STATE_USER_1` selector and `recolor = black, opa = LV_OPA_100` as the snippet in #10153. Stock LVGL 9.3.0 keeps the image white forever; with the fix it is recolored and follows the button.
3. **props after `lv_obj_add_style()` + `lv_obj_report_style_change()`** — documented workaround, works on both builds.

Tap the button to change the recolor color of the shared styles.

`LV_OBJ_STYLE_CACHE` is disabled by default in LVGL 9.3.0, so `sdkconfig.defaults` enables it explicitly. It is enabled by default since LVGL 9.6.

## Build

Built with ESP-IDF v5.5.1. Dependencies (`lvgl` 9.3.0, `esp_lvgl_port`, GT911 driver) are pulled by the component manager on the first build.

```sh
idf.py set-target esp32p4
idf.py build
idf.py -p <PORT> flash monitor
```

## Before / after builds

`patch/` contains the two versions of `src/core/lv_obj_style.c`:

- `lv_obj_style.c.orig` — stock LVGL 9.3.0
- `lv_obj_style.c.fixed` — refreshes the object style cache in `lv_obj_refresh_style()`

```powershell
# stock build (card 2 stays white)
.\revert_fix.ps1
idf.py build

# fixed build (card 2 is recolored)
.\apply_fix.ps1
idf.py build
```
