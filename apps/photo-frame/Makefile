CROSS_COMPILE ?= arm-linux-gnueabi-
CC            := $(CROSS_COMPILE)gcc
CFLAGS        := -O2 -Wall -Wextra -std=gnu11 -DLV_CONF_INCLUDE_SIMPLE \
                 -I. -Ithird_party -Ithird_party/libjpeg -Ithird_party/lvgl -Ithird_party/lvgl/src
LDFLAGS       := -static -lm -lpthread

TARGET        := photo-frame
LIBJPEG       := third_party/libjpeg/libjpeg.a
LIBLVGL       := third_party/lvgl/liblvgl.a
SRCS          := main.c image_loader.c web_server.c klipper_client.c klipper_ui.c

.PHONY: all clean

all: $(TARGET)

$(LIBJPEG):
	./build_libjpeg.sh

$(LIBLVGL): lv_conf.h
	./build_lvgl.sh

web_html.h: web/index.html
	python3 -c 'import pathlib; d=pathlib.Path("web/index.html").read_bytes(); \
	out=["static const unsigned char web_index_html[] = {"]; \
	out+=[",".join(str(b) for b in d[i:i+20])+"," for i in range(0,len(d),20)]; \
	out+=["0};", f"static const size_t web_index_html_len = {len(d)};"]; \
	pathlib.Path("web_html.h").write_text("\n".join(out)+"\n")'

$(TARGET): $(SRCS) web_html.h $(LIBJPEG) $(LIBLVGL) lv_conf.h image_loader.h web_server.h klipper_client.h klipper_ui.h
	$(CC) $(CFLAGS) -Wno-unused-function -o $@ $(SRCS) $(LIBLVGL) $(LIBJPEG) $(LDFLAGS)
	$(CROSS_COMPILE)strip $@
	@ls -lh $@

clean:
	rm -f $(TARGET) web_html.h
