CROSS_COMPILE ?= arm-linux-gnueabi-
CC = $(CROSS_COMPILE)gcc
LVGL = third_party/lvgl
CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Werror -DLV_CONF_INCLUDE_SIMPLE -I. -I$(LVGL) -I$(LVGL)/src

marlin-ui: file_list.h han14.h han14.dat main.c display.c web_server.c web_html.h $(LVGL)/liblvgl.a
	$(CC) $(CFLAGS) -static -s -o $@ main.c display.c web_server.c $(LVGL)/liblvgl.a -lm -lpthread

web_html.h: web/index.html gen_web_html.py
	python3 ./gen_web_html.py web/index.html web_html.h

$(LVGL)/liblvgl.a: lv_conf.h build_lvgl.sh
	bash ./build_lvgl.sh
