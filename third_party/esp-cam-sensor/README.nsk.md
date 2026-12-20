Register tables from [esp-video-components](https://github.com/espressif/esp-video-components) commit b539ccf, component `esp_cam_sensor`, unmodified. Apache-2.0, see LICENSE.

Only the 640×480 UYVY tables for the two sensors of the ESP-Mosaico camera module are included. `src/rv32/camera.c` defines the types they need and does the probing and streaming.
