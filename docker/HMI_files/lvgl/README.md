# LVGL display GUI

The GUI (TFT file) the panels flash to their Nextion display to run the LVGL display driver. There
is one file per screen and orientation:

| File                              | Panels                                                        |
| --------------------------------- | ------------------------------------------------------------- |
| `gui_eu.tft`                      | EU panels, and US panels in horizontal orientation (buttons on the right): same screen and orientation |
| `gui_us_vertical.tft`             | US panels in vertical orientation                              |
| `gui_us_horizontal_mirrored.tft`  | US panels in mirrored horizontal orientation (buttons on the left) |

Panels download theirs from `/download_tft/<panel id>` and check it against `/checksum_tft_file/<panel id>`.
A new file can also be uploaded with `POST /save_new_tft_file` (fields `tft_file_type`: `eu`, `us_vertical`
or `us_horizontal_mirrored`, and `tft_file`). The paths are in `GUI_FILES` (web/views.py) and
`MqttManagerConfig::_tft_file_path()` (MQTTManager).
