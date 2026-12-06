// SPDX-License-Identifier: GPL-2.0
/*
 * Sitronix ST7703 720x1280 MIPI-DSI panel of the Sony NW-WM1ZM2 (ICX1298), for Linux 6.12.
 *
 * Port of Sony's GPL panel-sitronix-st7703-icx.c (5.4 tree):
 *   Copyright (C) 2011-2014 Freescale Semiconductor, Inc.
 *   Copyright 2018-2023 Sony Corporation
 * The init sequences, power-up order, delays and timing are Sony's. Left out for now: Sony's ESD check
 * thread, the TE interrupt and the debug sysfs files.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/media-bus-format.h>
#include <linux/module.h>
#include <linux/of.h>
#include <video/mipi_display.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#define SETDISP		0xb2
#define SETRGBIF	0xb3
#define SETCYC		0xb4
#define SETBGP		0xb5
#define SETVCOM		0xb6
#define SETPOWER_EXT	0xb8
#define SETEXTC		0xb9
#define SETMIPI		0xba
#define SETVDC		0xbc
#define SETPCR		0xbf
#define SETSCR		0xc0
#define SETPOWER	0xc1
#define SETECO		0xc6
#define SETIO		0xc7
#define SETPANEL	0xcc
#define SETGAMMA	0xe0
#define SETEQ		0xe3
#define SETGIP1		0xe9
#define SETGIP2		0xea
#define GETID		0x04

struct icx_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset, *pwrp, *pwrn;
	u8 id;
};

static inline struct icx_panel *to_icx(struct drm_panel *p) { return container_of(p, struct icx_panel, panel); }

#define W(ctx, seq...) do {							\
	static const u8 d_[] = { seq };						\
	int r_ = mipi_dsi_generic_write((ctx)->dsi, d_, sizeof(d_));		\
	if (r_ < 0) dev_err(&(ctx)->dsi->dev, "write 0x%02x: %d\n", d_[0], r_);	\
} while (0)

static void init_0x38(struct icx_panel *ctx)
{
	W(ctx, SETMIPI, 0x33, 0x81, 0x05, 0xF9, 0x10, 0x10, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x44, 0x25, 0x00, 0x91, 0x0A, 0x00, 0x00, 0x02, 0x4F, 0x11, 0x00, 0x00, 0x37);
	W(ctx, SETPOWER_EXT, 0x75);
	W(ctx, SETPCR, 0x02, 0x11, 0x00);
	W(ctx, SETRGBIF, 0x07, 0x0B, 0x1E, 0x1E, 0x03, 0xFF, 0x00, 0x00, 0x00, 0x00);
	W(ctx, SETSCR, 0x73, 0x73, 0x50, 0x50, 0x00, 0x00, 0x08, 0x70, 0x00);
	W(ctx, SETVDC, 0x46);
	W(ctx, SETPANEL, 0x07);
	W(ctx, SETCYC, 0x80);
	W(ctx, SETDISP, 0xC8, 0x12, 0x30);
	W(ctx, SETEQ, 0x07, 0x07, 0x0B, 0x0B, 0x03, 0x0B, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x80, 0xC0, 0x10);
	W(ctx, SETPOWER, 0x82, 0x80, 0x35, 0x35, 0x99, 0xF1, 0x7F, 0x7F, 0x3F, 0x3F, 0x3F, 0x3F);
	W(ctx, SETECO, 0x01, 0x00, 0xFF, 0xFF, 0x00, 0x20);
	W(ctx, SETIO, 0x10, 0x00);
	W(ctx, SETBGP, 0x0B, 0x0B);
	W(ctx, SETVCOM, 0x68, 0x68);
	W(ctx, SETGIP1, 0xC2, 0x10, 0x04, 0x05, 0x00, 0x05, 0xA0, 0x12, 0x31, 0x23, 0x1F, 0x80, 0x05, 0xE2,
	  0x17, 0x08, 0x0C, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x0C, 0x00, 0x0C, 0x00, 0x00, 0x00, 0x88, 0x64,
	  0x64, 0x20, 0x88, 0x88, 0x88, 0x88, 0x88, 0x02, 0x88, 0x88, 0x75, 0x75, 0x31, 0x88, 0x88, 0x88,
	  0x88, 0x88, 0x13, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x00);
	W(ctx, SETGIP2, 0x00, 0x1A, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x88, 0x13,
	  0x13, 0x57, 0x88, 0x88, 0x88, 0x88, 0x88, 0x75, 0x88, 0x88, 0x02, 0x02, 0x46, 0x88, 0x88, 0x88,
	  0x88, 0x88, 0x64, 0x88, 0x23, 0x08, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x05, 0xB0, 0x00, 0x00, 0x00, 0x00);
	W(ctx, SETGAMMA, 0x0F, 0x1D, 0x24, 0x33, 0x34, 0x3F, 0x4C, 0x48, 0x08, 0x11, 0x12, 0x15, 0x12, 0x13,
	  0x14, 0x13, 0x1A, 0x00, 0x09, 0x09, 0x25, 0x24, 0x2F, 0x3B, 0x31, 0x06, 0x08, 0x09, 0x0D, 0x10,
	  0x0D, 0x10, 0x0F, 0x0C);
}

static void init_0x01(struct icx_panel *ctx)
{
	W(ctx, SETMIPI, 0x33, 0x81, 0x05, 0xF9, 0x0E, 0x06, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x44, 0x25, 0x00, 0x91, 0x0A, 0x00, 0x00, 0x01, 0x4F, 0x11, 0x00, 0x00, 0x37);
	W(ctx, SETPOWER_EXT, 0x76);
	W(ctx, SETPCR, 0x02, 0x11, 0x00);
	W(ctx, SETRGBIF, 0x10, 0x10, 0x28, 0x28, 0x03, 0xFF, 0x00, 0x00, 0x00, 0x00);
	W(ctx, SETSCR, 0x73, 0x73, 0x50, 0x50, 0x00, 0x00, 0x12, 0x70, 0x00);
	W(ctx, SETVDC, 0x4E);
	W(ctx, SETPANEL, 0x07);
	W(ctx, SETCYC, 0x80);
	W(ctx, SETDISP, 0xC8, 0x12, 0xF0);
	W(ctx, SETEQ, 0x03, 0x03, 0x03, 0x03, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x80, 0xC0, 0x10);
	W(ctx, SETPOWER, 0x83, 0x00, 0x32, 0x32, 0x99, 0xF1, 0xAF, 0xAF, 0x8C, 0x8C, 0x37, 0x37);
	W(ctx, SETECO, 0x82, 0x00, 0xBF, 0xFF, 0x00, 0xE0);
	W(ctx, SETIO, 0x10);
	W(ctx, SETBGP, 0x13, 0x13);
	W(ctx, SETVCOM, 0x77, 0x77);
	W(ctx, SETGIP1, 0xC8, 0x10, 0x06, 0x05, 0x01, 0x80, 0x5C, 0x12, 0x31, 0x23, 0x4F, 0x82, 0x80, 0x5C,
	  0x47, 0x08, 0x00, 0x20, 0x02, 0x00, 0x00, 0x00, 0x00, 0x20, 0x02, 0x00, 0x00, 0x00, 0xF5, 0x88,
	  0x87, 0x75, 0x53, 0x31, 0x11, 0x88, 0x88, 0x88, 0x88, 0xF4, 0x88, 0x86, 0x64, 0x42, 0x20, 0x00,
	  0x88, 0x88, 0x88, 0x88, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x00);
	W(ctx, SETGIP2, 0x00, 0x1A, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0xF8,
	  0x80, 0x02, 0x24, 0x46, 0x64, 0x88, 0x88, 0x88, 0x88, 0x81, 0xF8, 0x81, 0x13, 0x35, 0x57, 0x75,
	  0x88, 0x88, 0x88, 0x88, 0x23, 0x00, 0x00, 0x00, 0xC6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x80, 0x5C, 0x00, 0x00, 0x00, 0x00);
	W(ctx, SETGAMMA, 0x00, 0x1A, 0x1F, 0x2D, 0x32, 0x3F, 0x4F, 0x41, 0x07, 0x0C, 0x0C, 0x11, 0x12, 0x10,
	  0x13, 0x11, 0x19, 0x00, 0x1A, 0x1F, 0x2D, 0x32, 0x3F, 0x4F, 0x41, 0x07, 0x0C, 0x0C, 0x11, 0x12,
	  0x10, 0x13, 0x11, 0x19);
}

static int icx_prepare(struct drm_panel *panel)
{
	struct icx_panel *ctx = to_icx(panel);

	/* Sony's order: reset pulse, then the positive and negative panel supplies */
	gpiod_set_value_cansleep(ctx->reset, 1);
	usleep_range(2000, 2200);
	gpiod_set_value_cansleep(ctx->reset, 0);
	usleep_range(2000, 2200);
	gpiod_set_value_cansleep(ctx->reset, 1);
	usleep_range(10000, 10500);
	gpiod_set_value_cansleep(ctx->pwrp, 1);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(ctx->pwrn, 1);
	usleep_range(5000, 5500);
	return 0;
}

static int icx_enable(struct drm_panel *panel)
{
	struct icx_panel *ctx = to_icx(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;
	u8 id[3] = { 0 };
	int ret;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	W(ctx, SETEXTC, 0xF1, 0x12, 0x83);
	usleep_range(10000, 11000);

	ret = mipi_dsi_set_maximum_return_packet_size(dsi, sizeof(id));
	if (ret >= 0)
		ret = mipi_dsi_dcs_read(dsi, GETID, id, sizeof(id));
	if (ret < 0)
		dev_warn(&dsi->dev, "panel id read failed (%d), using the 0x38 sequence\n", ret);
	ctx->id = id[0];
	dev_info(&dsi->dev, "panel id %02x %02x %02x\n", id[0], id[1], id[2]);

	if (ctx->id == 0x01)
		init_0x01(ctx);
	else
		init_0x38(ctx);

	ret = mipi_dsi_dcs_set_tear_on(dsi, MIPI_DSI_DCS_TEAR_MODE_VBLANK);
	if (ret < 0)
		dev_warn(&dsi->dev, "tear on: %d\n", ret);

	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "exit sleep: %d\n", ret);
		return ret;
	}
	msleep(120);

	ret = mipi_dsi_dcs_set_display_on(dsi);
	if (ret < 0) {
		dev_err(&dsi->dev, "display on: %d\n", ret);
		return ret;
	}
	/* Sony waits 100 ms before the backlight; the DRM core turns it on right after this returns */
	msleep(100);
	return 0;
}

static int icx_disable(struct drm_panel *panel)
{
	struct icx_panel *ctx = to_icx(panel);
	struct mipi_dsi_device *dsi = ctx->dsi;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_set_display_off(dsi);
	usleep_range(5000, 10000);
	mipi_dsi_dcs_enter_sleep_mode(dsi);
	usleep_range(10000, 15000);
	return 0;
}

static int icx_unprepare(struct drm_panel *panel)
{
	struct icx_panel *ctx = to_icx(panel);

	gpiod_set_value_cansleep(ctx->pwrn, 0);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(ctx->pwrp, 0);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(ctx->reset, 0);
	return 0;
}

/* Sony's timing: 81 MHz, 720x1280, 60 Hz */
static const struct drm_display_mode icx_mode = {
	.clock = 81000,
	.hdisplay = 720,
	.hsync_start = 720 + 30,
	.hsync_end = 720 + 30 + 255,
	.htotal = 720 + 30 + 255 + 30,
	.vdisplay = 1280,
	.vsync_start = 1280 + 11,
	.vsync_end = 1280 + 11 + 3,
	.vtotal = 1280 + 11 + 3 + 7,
	.width_mm = 65,
	.height_mm = 117,
	.flags = DRM_MODE_FLAG_NHSYNC | DRM_MODE_FLAG_NVSYNC,
};

static const u32 icx_bus_format = MEDIA_BUS_FMT_RGB888_1X24;

static int icx_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct drm_display_mode *mode = drm_mode_duplicate(connector->dev, &icx_mode);

	if (!mode)
		return -ENOMEM;
	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;
	connector->display_info.bpc = 8;
	drm_display_info_set_bus_formats(&connector->display_info, &icx_bus_format, 1);
	drm_mode_probed_add(connector, mode);
	return 1;
}

static const struct drm_panel_funcs icx_funcs = {
	.prepare = icx_prepare,
	.enable = icx_enable,
	.disable = icx_disable,
	.unprepare = icx_unprepare,
	.get_modes = icx_get_modes,
};

static int icx_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct icx_panel *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->dsi = dsi;

	/* the bootloader leaves the panel running; start from Sony's "off" state like the 5.4 driver */
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "reset-gpios\n");
	ctx->pwrp = devm_gpiod_get(dev, "pwrp", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->pwrp))
		return dev_err_probe(dev, PTR_ERR(ctx->pwrp), "pwrp-gpios\n");
	ctx->pwrn = devm_gpiod_get(dev, "pwrn", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->pwrn))
		return dev_err_probe(dev, PTR_ERR(ctx->pwrn), "pwrn-gpios\n");

	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 4;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_HSE | MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_NO_EOT_PACKET;

	drm_panel_init(&ctx->panel, dev, &icx_funcs, DRM_MODE_CONNECTOR_DSI);
	ctx->panel.prepare_prev_first = true;
	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "backlight\n");
	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "dsi attach\n");
	}
	return 0;
}

static void icx_remove(struct mipi_dsi_device *dsi)
{
	struct icx_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id icx_of_match[] = {
	{ .compatible = "sony,icx1298-panel" },
	{ }
};
MODULE_DEVICE_TABLE(of, icx_of_match);

static struct mipi_dsi_driver icx_driver = {
	.probe = icx_probe,
	.remove = icx_remove,
	.driver = {
		.name = "panel-sony-icx1298",
		.of_match_table = icx_of_match,
	},
};
module_mipi_dsi_driver(icx_driver);

MODULE_DESCRIPTION("Sony NW-WM1ZM2 (ICX1298) ST7703 panel");
MODULE_LICENSE("GPL");
