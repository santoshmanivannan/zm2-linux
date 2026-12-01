# zm2-ui

LVGL 9.2.2 UI on the framebuffer with evdev touch. Not included: clone LVGL next to the sources.

```sh
git clone --depth 1 -b v9.2.2 https://github.com/lvgl/lvgl.git
make CC=aarch64-linux-gnu-gcc
```

`zm2ui.c` is the whole UI. `fonts/` holds Montserrat rebuilt with Latin-1, Latin Extended, Cyrillic and typographic
punctuation; DejaVu Sans and WenQuanYi Zen Hei are loaded at run time as fallbacks (`fonts-dejavu-core`,
`fonts-wqy-zenhei`). `zm2-bootanim.c` plays the boot animation from the player's own `/oem/media/bootanimation.zip`
(not included). The UI talks to the system through `zm2ctl`.
