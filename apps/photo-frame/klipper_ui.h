#ifndef KLIPPER_UI_H
#define KLIPPER_UI_H

#include "lvgl.h"

/* Rotary/button event codes matching main.c */
enum {
    KUI_EV_NONE = 0,
    KUI_EV_ROT_CW,
    KUI_EV_ROT_CCW,
    KUI_EV_CLICK,
    KUI_EV_LONG_PRESS,
};

/* Return values from klipper_ui_handle_event() */
enum {
    KUI_RET_HANDLED = 0,
    KUI_RET_OPEN_WHEEL,      /* Long-press on dashboard -> open right camera wheel menu */
    KUI_RET_SWITCH_PHOTO,    /* User clicked "Switch to Photo Frame" inside System menu */
};

void klipper_ui_init(lv_obj_t *parent);
void klipper_ui_show(void);
void klipper_ui_hide(void);
void klipper_ui_refresh(void);
int  klipper_ui_handle_event(int ev);

#endif /* KLIPPER_UI_H */
