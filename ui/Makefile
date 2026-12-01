CC=aarch64-linux-gnu-gcc
SYS=/home/claude/wm1zm2/ext/sysroot
CFLAGS=-O2 -I. -Ilvgl -I$(SYS)/include -DLV_CONF_INCLUDE_SIMPLE -Wno-unused-parameter
LVSRC=$(shell find lvgl/src -name '*.c')
LVOBJ=$(patsubst %.c,build/%.o,$(LVSRC))
FONTOBJ=$(patsubst %.c,build/%.o,$(wildcard fonts/*.c))
zm2-ui: build/zm2ui.o $(LVOBJ) $(FONTOBJ)
	$(CC) -static -o $@ $^ -L$(SYS)/lib -lasound -lpthread -lm -ldl
build/%.o: %.c lv_conf.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@
