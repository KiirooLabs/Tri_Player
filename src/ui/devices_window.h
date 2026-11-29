#ifndef TRI_PLAYER_DEVICES_WINDOW_H
#define TRI_PLAYER_DEVICES_WINDOW_H

unsigned int ui_load_device_image(void);
bool devices_window_powershot_debug_overlay_enabled(void);
void devices_window_init(void);
void devices_window_shutdown(void);
void devices_window_render(bool* open, bool* request_open);

#endif
