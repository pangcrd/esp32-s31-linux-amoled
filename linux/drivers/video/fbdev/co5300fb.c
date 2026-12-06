// SPDX-License-Identifier: GPL-2.0-only
/* CO5300 QSPI RGB565 framebuffer for the ESP32-S31 boot console.
 * Commands: 02 00 <DCS register> 00, all on IO0.
 * Pixels:   32 00 2c 00 on IO0, followed by data on IO0..IO3.
 * Panel defaults follow Espressif esp_lcd_co5300; vendor sequences may differ.
 */
#include <linux/delay.h>
#include <linux/fb.h>
#include <linux/gpio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/sched.h>
#include <linux/spi/spi.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>

/* Full-frame DMA is board-tested. Opt in to partial GRAM windows only when
 * comparing the login black-screen failure on the actual panel. */
static bool partial_updates;
module_param(partial_updates, bool, 0644);
MODULE_PARM_DESC(partial_updates, "Enable partial GRAM windows (default: full-frame refresh)");

/* Opt in: hashing a full frame adds CPU work to every diagnostic flush. */
static bool render_diagnostics;
module_param(render_diagnostics, bool, 0644);
MODULE_PARM_DESC(render_diagnostics, "Measure rendered pixels before SPI submission");

struct co5300fb_render_stats {
	u64 samples;
	u32 first, last, bytes, nonzero_bytes, hash;
	u32 rotation;
	u32 sample_offset;
	u16 fb_sample, tx_sample;
	bool sample_valid;
};

struct co5300fb_stats {
	u64 flushes, errors, full_flushes;
	u64 render_us, spi_us, total_us;
	u64 full_render_us, full_spi_us, full_total_us, max_full_us;
	u32 first, last, bytes;
};

struct co5300fb_panel_test_stats {
	u64 runs, errors;
	u32 mode, windows, bytes, cfirst, clast, rfirst, rlast;
	u16 color;
	int last_error;
};

/* Retain the first events after release; later cursor work must not overwrite
 * the frame/command that explains the login flash. Fits one sysfs page. */
#define CO5300FB_TRACE_EVENTS 20
struct co5300fb_trace_event {
	u64 ms, flush;
	u32 first, last, damage_first, damage_last, bytes, nonzero, hash, rotation;
	u16 fb_sample, tx_sample;
	int ret;
	u8 type, source, cmd, len, data[4];
	bool sample_valid;
};

struct co5300fb {
	struct spi_device *spi;
	struct gpio_desc *reset;
	struct fb_deferred_io defio;
	spinlock_t damage_lock;
	struct mutex io_lock; /* Serialize complete windows and runtime settings. */
	bool dirty, stopped;
	bool panel_test_active, quiet_commands; /* Protected by io_lock. */
	bool update_held; /* Assemble a framebuffer without showing partial stages. */
	u32 panel_test_mode;
	u32 first, last, width, height, xoff, yoff;
	u32 rotation;
	struct co5300fb_stats stats; /* Protected by damage_lock. */
	struct co5300fb_render_stats render_stats; /* Protected by io_lock. */
	struct co5300fb_panel_test_stats test_stats; /* Protected by io_lock. */
	bool trace_started; /* Trace fields protected by io_lock after probe. */
	u32 trace_count;
	u64 trace_start_ns;
	struct co5300fb_trace_event trace[CO5300FB_TRACE_EVENTS];
	u32 palette[16];
	u8 *command, *pixels;
};

static struct co5300fb_trace_event *co5300fb_trace_event(struct co5300fb *p,
						      u8 type, u8 source)
{
	struct co5300fb_trace_event *e;

	if (!p->trace_started || p->trace_count == CO5300FB_TRACE_EVENTS)
		return NULL;
	e = &p->trace[p->trace_count++];
	memset(e, 0, sizeof(*e));
	e->ms = div_u64(ktime_get_ns() - p->trace_start_ns, 1000000);
	e->type = type;
	e->source = source;
	return e;
}

static void co5300fb_trace_start(struct co5300fb *p)
{
	p->trace_count = 0;
	p->trace_start_ns = ktime_get_ns();
	p->trace_started = true;
	co5300fb_trace_event(p, 'H', 0);
}

static void co5300fb_trace_command(struct co5300fb *p, u8 cmd,
				  const u8 *data, size_t len, int ret)
{
	struct co5300fb_trace_event *e;

	/* Successful address commands belong to the frame entry. Retain errors
	 * and every other command, especially 28h/10h/51h/53h and re-init. */
	if (!ret && (cmd == 0x2a || cmd == 0x2b))
		return;
	e = co5300fb_trace_event(p, 'C', 0);
	if (!e)
		return;
	e->cmd = cmd;
	e->len = len;
	if (len)
		memcpy(e->data, data, min(len, sizeof(e->data)));
	e->ret = ret;
}

static void co5300fb_trace_reset(struct co5300fb *p, u8 level, int ret)
{
	struct co5300fb_trace_event *e = co5300fb_trace_event(p, 'X', 0);

	if (e) {
		e->cmd = level;
		e->ret = ret;
	}
}

static int co5300fb_command(struct co5300fb *p, u8 cmd,
			    const u8 *data, size_t len)
{
	struct spi_transfer t = {
		.tx_buf = p->command, .len = 4 + len,
		.tx_nbits = SPI_NBITS_SINGLE,
	};

	if (len > 255)
		return -EINVAL;
	p->command[0] = 0x02;
	p->command[1] = 0;
	p->command[2] = cmd;
	p->command[3] = 0;
	if (len)
		memcpy(p->command + 4, data, len);
	{
		int ret = spi_sync_transfer(p->spi, &t, 1);

		co5300fb_trace_command(p, cmd, data, len, ret);
		/* Row commands must not feed printk back into fbcon redraws. */
		if (!p->quiet_commands && cmd != 0x2a && cmd != 0x2b)
			dev_info(&p->spi->dev,
				 "DIAG cmd 0x%02x len %zu tx=%*ph -> %d\n",
				 cmd, len, (int)(4 + len), p->command, ret);
		return ret;
	}
}

/* Shared by normal fbdev flushes and direct panel tests. Caller holds io_lock.
 * Keep one CS assertion across the single-lane RAMWR header and quad payload;
 * the SPI core splits the payload at the controller's existing DMA limit. */
static int co5300fb_write_window(struct co5300fb *p, u32 cfirst, u32 clast,
				 u32 rfirst, u32 rlast, u32 bytes)
{
	u8 address[4];
	struct spi_transfer t[2] = {
		{ .tx_buf = p->command, .len = 4, .tx_nbits = SPI_NBITS_SINGLE },
		{ .tx_buf = p->pixels, .len = bytes, .tx_nbits = SPI_NBITS_QUAD },
	};
	int ret;

	address[0] = cfirst >> 8;
	address[1] = cfirst;
	address[2] = clast >> 8;
	address[3] = clast;
	ret = co5300fb_command(p, 0x2a, address, sizeof(address));
	if (ret)
		return ret;
	address[0] = rfirst >> 8;
	address[1] = rfirst;
	address[2] = rlast >> 8;
	address[3] = rlast;
	ret = co5300fb_command(p, 0x2b, address, sizeof(address));
	if (ret)
		return ret;
	p->command[0] = 0x32;
	p->command[1] = 0;
	p->command[2] = 0x2c;
	p->command[3] = 0;
	return spi_sync_transfer(p->spi, t, ARRAY_SIZE(t));
}

/*
 * Rotation 0 keeps the proven clockwise software mapping:
 * logical (x, y) -> GRAM (yoff + height - 1 - y, xoff + x).
 * xoff/yoff describe the unrotated logical axes for the existing DT.
 * Read 16x16 tiles to avoid a full-height strided source scan. Output is
 * still row-major GRAM order, RGB565 MSB first, in one even-sized window.
 * Rotation is relative to this landscape view; portrait is selected at
 * probe time so fbcon and mmap never see changing framebuffer dimensions.
 */
static void co5300fb_render(struct fb_info *info, u32 first, u32 last)
{
	struct co5300fb *p = info->par;
	const u16 *fb = (const u16 *)info->screen_buffer;
	u32 rows = last - first + 1;
	u32 xb, yb, x, y;

	for (xb = 0; xb < p->width; xb += 16) {
		u32 xe = min(xb + 16, p->width);

		for (yb = first; yb <= last; yb += 16) {
			u32 ye = min(yb + 16, last + 1);

			for (y = yb; y < ye; y++) {
				const u16 *src = fb + y * p->width + xb;
				u32 offset, step;

				switch (p->rotation) {
				case 180:
					offset = 2 * ((p->width - 1 - xb) * rows + y - first);
					step = rows * 2;
					break;
				case 90:
					offset = 2 * ((y - first) * p->width + xb);
					step = 2;
					break;
				case 270:
					offset = 2 * ((last - y) * p->width + p->width - 1 - xb);
					step = 2;
					break;
				default:
					offset = 2 * (xb * rows + last - y);
					step = rows * 2;
					break;
				}

				for (x = xb; x < xe; x++) {
					u16 pixel = READ_ONCE(*src++);
					u8 *dst = p->pixels + offset;

					dst[0] = pixel >> 8;
					dst[1] = pixel;
					if (p->rotation == 180 || p->rotation == 270)
						offset -= step;
					else
						offset += step;
				}
			}
		}
		cond_resched();
	}
}

/* Diagnostics inspect exactly the rendered bytes passed to SPI. The sample
 * is logical (265,240), the white belly of the positioned 230x240 Tux.
 * Counts/hash describe the pre-SPI CPU buffer, not on-wire measurements. */
static void co5300fb_sample_render(struct fb_info *info, u32 first, u32 last,
				  struct co5300fb_render_stats *s)
{
	struct co5300fb *p = info->par;
	u32 rows = last - first + 1, offset = 0, i;
	const u32 x = 265, y = 240;

	s->samples++;
	s->first = first;
	s->last = last;
	s->bytes = p->width * rows * 2;
	s->rotation = p->rotation;
	s->nonzero_bytes = 0;
	s->hash = 2166136261U;
	for (i = 0; i < s->bytes; i++) {
		u8 byte = p->pixels[i];

		s->nonzero_bytes += !!byte;
		s->hash = (s->hash ^ byte) * 16777619U;
	}
	s->sample_valid = x < p->width && y < p->height && y >= first && y <= last;
	s->sample_offset = 0;
	s->fb_sample = 0;
	s->tx_sample = 0;
	if (!s->sample_valid)
		return;
	switch (p->rotation) {
	case 90:
		offset = 2 * ((y - first) * p->width + x);
		break;
	case 180:
		offset = 2 * ((p->width - 1 - x) * rows + y - first);
		break;
	case 270:
		offset = 2 * ((last - y) * p->width + p->width - 1 - x);
		break;
	default:
		offset = 2 * (x * rows + last - y);
		break;
	}
	s->sample_offset = offset;
	s->fb_sample = READ_ONCE(((u16 *)info->screen_buffer)[y * p->width + x]);
	s->tx_sample = ((u16)p->pixels[offset] << 8) | p->pixels[offset + 1];
}

static void co5300fb_measure_render(struct fb_info *info, u32 first, u32 last)
{
	struct co5300fb *p = info->par;

	co5300fb_sample_render(info, first, last, &p->render_stats);
}

static struct co5300fb_trace_event *co5300fb_trace_frame(struct fb_info *info,
						      u32 first, u32 last,
						      u8 source, bool measured)
{
	struct co5300fb *p = info->par;
	struct co5300fb_render_stats sample = {0};
	struct co5300fb_trace_event *e = co5300fb_trace_event(p, 'F', source);

	if (!e)
		return NULL;
	if (measured)
		sample = p->render_stats;
	else
		co5300fb_sample_render(info, first, last, &sample);
	e->first = first;
	e->last = last;
	e->bytes = sample.bytes;
	e->nonzero = sample.nonzero_bytes;
	e->hash = sample.hash;
	e->rotation = sample.rotation;
	e->sample_valid = sample.sample_valid;
	e->fb_sample = sample.fb_sample;
	e->tx_sample = sample.tx_sample;
	return e;
}

/* Caller holds io_lock, including across reset/init for synchronous recovery. */
static int co5300fb_flush_locked(struct fb_info *info, u32 first, u32 last,
				  u8 source, u32 damage_first, u32 damage_last)
{
	struct co5300fb *p = info->par;
	struct co5300fb_trace_event *event;
	u32 cfirst, clast, rfirst, rlast;
	u32 bytes = p->width * (last - first + 1) * 2;
	u64 begin, rendered, finish;
	unsigned long flags;
	bool measured;
	int ret;

	begin = ktime_get_ns();
	if (p->rotation == 90 || p->rotation == 270) {
		cfirst = p->yoff;
		clast = p->yoff + p->width - 1;
		rfirst = p->xoff + (p->rotation == 90 ? first : p->height - 1 - last);
		rlast = p->xoff + (p->rotation == 90 ? last : p->height - 1 - first);
	} else {
		cfirst = p->yoff + (p->rotation == 180 ? first : p->height - 1 - last);
		clast = p->yoff + (p->rotation == 180 ? last : p->height - 1 - first);
		rfirst = p->xoff;
		rlast = p->xoff + p->width - 1;
	}
	co5300fb_render(info, first, last);
	measured = READ_ONCE(render_diagnostics);
	if (measured)
		co5300fb_measure_render(info, first, last);
	/* Snapshot the CPU payload before SPI, independently of the opt-in
	 * render_stats. Once the bounded capture is full this adds no hashing. */
	event = co5300fb_trace_frame(info, first, last, source, measured);
	if (event) {
		event->damage_first = damage_first;
		event->damage_last = damage_last;
	}
	rendered = ktime_get_ns();
	ret = co5300fb_write_window(p, cfirst, clast, rfirst, rlast, bytes);
	finish = ktime_get_ns();
	spin_lock_irqsave(&p->damage_lock, flags);
	p->stats.flushes++;
	if (event) {
		event->flush = p->stats.flushes;
		event->ret = ret;
	}
	p->stats.errors += !!ret;
	p->stats.first = first;
	p->stats.last = last;
	p->stats.bytes = bytes;
	p->stats.render_us = div_u64(rendered - begin, 1000);
	p->stats.spi_us = div_u64(finish - rendered, 1000);
	p->stats.total_us = div_u64(finish - begin, 1000);
	if (!ret && !first && last == p->height - 1) {
		p->stats.full_flushes++;
		p->stats.full_render_us = p->stats.render_us;
		p->stats.full_spi_us = p->stats.spi_us;
		p->stats.full_total_us = p->stats.total_us;
		p->stats.max_full_us = max(p->stats.max_full_us, p->stats.total_us);
	}
	spin_unlock_irqrestore(&p->damage_lock, flags);
	return ret;
}

static int co5300fb_flush(struct fb_info *info, u32 first, u32 last,
			   u32 damage_first, u32 damage_last)
{
	struct co5300fb *p = info->par;
	int ret = 0;

	mutex_lock(&p->io_lock);
	/* A held direct pattern must survive pending fbcon/cursor work. Writes
	 * still update screen_buffer; releasing the test requests a full redraw. */
	if (!p->panel_test_active && !p->update_held)
		ret = co5300fb_flush_locked(info, first, last, 'D', damage_first, damage_last);
	mutex_unlock(&p->io_lock);
	return ret;
}

/* Hold display updates only; fbcon and /dev/fbN keep drawing into RAM.
 * Release submits the complete current framebuffer, never a cached clear. */
static ssize_t update_hold_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 request;
	int ret = 0;

	if (kstrtou32(buf, 10, &request) || request > 1)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	if (request) {
		p->update_held = true;
	} else if (p->update_held) {
		if (!info->screen_buffer || !p->pixels || !p->command) {
			ret = -ENODEV;
			goto out;
		}
		p->update_held = false;
		co5300fb_trace_start(p);
		/* An explicit panel_test continues to own GRAM until released. */
		if (!p->panel_test_active)
			ret = co5300fb_flush_locked(info, 0, p->height - 1, 'H', 0, p->height - 1);
	}
out:
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(update_hold);

static ssize_t display_trace_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 i;
	int n;

	mutex_lock(&p->io_lock);
	n = sysfs_emit(buf,
		"started=%c events=%u capacity=%u full=%c held=%c test=%c\n"
		"F origins: H=hold-release D=deferred R=reinit-draw; nz=0 means all-zero payload\n"
		"belly=fb/tx at (265,240); v=sample-valid; rc=SPI result\n",
		p->trace_started ? 'Y' : 'N', p->trace_count, CO5300FB_TRACE_EVENTS,
		p->trace_count == CO5300FB_TRACE_EVENTS ? 'Y' : 'N',
		p->update_held ? 'Y' : 'N', p->panel_test_active ? 'Y' : 'N');
	for (i = 0; i < p->trace_count; i++) {
		const struct co5300fb_trace_event *e = &p->trace[i];

		if (e->type == 'F')
			n += sysfs_emit_at(buf, n,
				"%u +%llums F:%c f=%llu rows=%u..%u d=%u..%u n=%u nz=%u hash=%08x rot=%u belly=%04x/%04x v=%c rc=%d\n",
				i + 1, e->ms, e->source, e->flush, e->first, e->last,
				e->damage_first, e->damage_last, e->bytes, e->nonzero, e->hash, e->rotation,
				e->fb_sample, e->tx_sample, e->sample_valid ? 'Y' : 'N', e->ret);
		else if (e->type == 'C')
			n += sysfs_emit_at(buf, n,
				"%u +%llums C cmd=%02x len=%u data=%02x%02x%02x%02x rc=%d\n",
				i + 1, e->ms, e->cmd, e->len, e->data[0], e->data[1],
				e->data[2], e->data[3], e->ret);
		else if (e->type == 'X')
			n += sysfs_emit_at(buf, n, "%u +%llums X reset-raw=%u rc=%d\n",
					   i + 1, e->ms, e->cmd, e->ret);
		else
			n += sysfs_emit_at(buf, n, "%u +%llums H release\n", i + 1, e->ms);
	}
	mutex_unlock(&p->io_lock);
	return n;
}
static DEVICE_ATTR_RO(display_trace);

/* Reading stats must not printk into fbcon and trigger more display work. */
static ssize_t flush_stats_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	struct co5300fb_stats stats;
	unsigned long flags;

	spin_lock_irqsave(&p->damage_lock, flags);
	stats = p->stats;
	spin_unlock_irqrestore(&p->damage_lock, flags);
	return sysfs_emit(buf,
		"flushes=%llu errors=%llu rows=%u..%u bytes=%u\n"
		"render_us=%llu spi_us=%llu total_us=%llu\n"
		"full_flushes=%llu full_render_us=%llu full_spi_us=%llu\n"
		"full_total_us=%llu max_full_us=%llu\n",
		stats.flushes, stats.errors, stats.first, stats.last, stats.bytes,
		stats.render_us, stats.spi_us, stats.total_us,
		stats.full_flushes, stats.full_render_us, stats.full_spi_us,
		stats.full_total_us, stats.max_full_us);
}
static DEVICE_ATTR_RO(flush_stats);

static ssize_t render_stats_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	struct co5300fb_render_stats s;
	int reset_raw;

	mutex_lock(&p->io_lock);
	s = p->render_stats;
	reset_raw = gpiod_get_raw_value_cansleep(p->reset);
	mutex_unlock(&p->io_lock);
	return sysfs_emit(buf,
		"enabled=%c samples=%llu rows=%u..%u bytes=%u nonzero_bytes=%u hash=%08x\n"
		"sample_x=265 sample_y=240 sample_valid=%c fb_rgb565=%04x tx_rgb565=%04x tx_offset=%u\n"
		"width=%u height=%u stride=%u rotation=%u reset_raw=%d\n",
		READ_ONCE(render_diagnostics) ? 'Y' : 'N', s.samples,
		s.first, s.last, s.bytes, s.nonzero_bytes, s.hash,
		s.sample_valid ? 'Y' : 'N', s.fb_sample, s.tx_sample, s.sample_offset,
		p->width, p->height, info->fix.line_length, s.rotation, reset_raw);
}
static DEVICE_ATTR_RO(render_stats);

static void co5300fb_damage(struct fb_info *info, u32 first, u32 last,
			    unsigned long delay);

static void co5300fb_test_fill(struct co5300fb *p, u32 bytes, u16 color)
{
	u32 i;

	for (i = 0; i < bytes; i += 2) {
		p->pixels[i] = color >> 8;
		p->pixels[i + 1] = color;
	}
}

/* Direct GRAM writes: never read/modify screen_buffer or call the renderer. */
static int co5300fb_panel_test_locked(struct fb_info *info, u32 mode)
{
	struct co5300fb *p = info->par;
	struct co5300fb_panel_test_stats *s = &p->test_stats;
	bool portrait = p->rotation == 90 || p->rotation == 270;
	u32 columns = portrait ? p->width : p->height;
	u32 rows = portrait ? p->height : p->width;
	u32 bytes = p->width * p->height * 2;
	int ret;

	p->panel_test_active = true;
	p->panel_test_mode = mode;
	s->runs++;
	s->mode = mode;
	s->windows = 0;
	s->bytes = 0;
	s->last_error = 0;
	s->cfirst = p->yoff;
	s->clast = p->yoff + columns - 1;
	s->rfirst = p->xoff;
	s->rlast = p->xoff + rows - 1;
	s->color = mode == 1 ? 0xf800 : 0;
	co5300fb_test_fill(p, bytes, s->color);
	ret = co5300fb_write_window(p, s->cfirst, s->clast, s->rfirst, s->rlast, bytes);
	if (ret)
		goto error;
	s->windows++;
	s->bytes += bytes;
	if (mode == 2) {
		u32 cw = max_t(u32, 2, (columns / 2) & ~1U);
		u32 rh = max_t(u32, 2, (rows / 2) & ~1U);

		s->cfirst = p->yoff + (((columns - cw) / 2) & ~1U);
		s->clast = s->cfirst + cw - 1;
		s->rfirst = p->xoff + (((rows - rh) / 2) & ~1U);
		s->rlast = s->rfirst + rh - 1;
		s->color = 0x07e0;
		bytes = cw * rh * 2;
		co5300fb_test_fill(p, bytes, s->color);
		ret = co5300fb_write_window(p, s->cfirst, s->clast, s->rfirst, s->rlast, bytes);
		if (ret)
			goto error;
		s->windows++;
		s->bytes += bytes;
	}
	return 0;
error:
	s->errors++;
	s->last_error = ret;
	p->panel_test_active = false;
	p->panel_test_mode = 0;
	co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	return ret;
}

static ssize_t panel_test_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 mode;
	int ret = 0;

	if (kstrtou32(buf, 10, &mode) || mode > 2)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	if (!mode) {
		p->panel_test_active = false;
		p->panel_test_mode = 0;
		co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	} else {
		ret = co5300fb_panel_test_locked(info, mode);
	}
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(panel_test);

static ssize_t panel_test_stats_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	struct co5300fb_panel_test_stats s;
	u32 mode;
	bool active;

	mutex_lock(&p->io_lock);
	s = p->test_stats;
	mode = p->panel_test_mode;
	active = p->panel_test_active;
	mutex_unlock(&p->io_lock);
	return sysfs_emit(buf,
		"active=%c mode=%u last_mode=%u runs=%llu errors=%llu last_error=%d\n"
		"windows=%u bytes=%u columns=%u..%u rows=%u..%u color_rgb565=%04x\n",
		active ? 'Y' : 'N', mode, s.mode, s.runs, s.errors, s.last_error,
		s.windows, s.bytes, s.cfirst, s.clast, s.rfirst, s.rlast, s.color);
}
static DEVICE_ATTR_RO(panel_test_stats);

/* DCS 35h with M=0 enables vertical-blank TE output; 34h is actual TE-off. */
static ssize_t panel_te_off_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 request;
	int ret;

	if (kstrtou32(buf, 10, &request) || request != 1)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	p->quiet_commands = true;
	ret = co5300fb_command(p, 0x34, NULL, 0);
	p->quiet_commands = false;
	if (!ret)
		co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(panel_te_off);

static ssize_t panel_reinit_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count);
static DEVICE_ATTR_WO(panel_reinit);

static ssize_t panel_reinit_draw_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count);
static DEVICE_ATTR_WO(panel_reinit_draw);

/* Explicit recovery experiment only: a black RAMWR does not itself send
 * sleep/display-off commands. Do not silently reinitialize a healthy panel. */
static ssize_t panel_resume_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u8 value;
	u32 request;
	int ret;

	if (kstrtou32(buf, 10, &request) || request != 1)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	ret = gpiod_get_raw_value_cansleep(p->reset);
	if (ret <= 0) {
		ret = ret < 0 ? ret : -EHOSTDOWN;
		goto out;
	}
	ret = co5300fb_command(p, 0x11, NULL, 0);
	if (ret)
		goto out;
	/* Datasheet SLPOUT settling time; keep probe's supplier init unchanged. */
	msleep(120);
	value = 0x20;
	ret = co5300fb_command(p, 0x53, &value, 1);
	if (ret)
		goto out;
	value = 0xff;
	ret = co5300fb_command(p, 0x51, &value, 1);
	if (ret)
		goto out;
	ret = co5300fb_command(p, 0x63, &value, 1);
	if (ret)
		goto out;
	ret = co5300fb_command(p, 0x29, NULL, 0);
	if (!ret)
		co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
out:
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(panel_resume);

static ssize_t spi_freq_hz_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(to_spi_device(dev)->max_speed_hz));
}

static ssize_t spi_freq_hz_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct spi_device *spi = to_spi_device(dev);
	struct fb_info *info = spi_get_drvdata(spi);
	struct co5300fb *p = info->par;
	u32 hz;

	if (kstrtou32(buf, 10, &hz) || !hz ||
	    hz < spi->controller->min_speed_hz || hz > spi->controller->max_speed_hz)
		return -EINVAL;
	/* All transfers use the SPI device default speed. Do not change it
	 * between CASET, RASET and RAMWR of a deferred-I/O window. */
	mutex_lock(&p->io_lock);
	WRITE_ONCE(spi->max_speed_hz, hz);
	mutex_unlock(&p->io_lock);
	return count;
}
static DEVICE_ATTR_RW(spi_freq_hz);

static ssize_t rotation_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;

	return sysfs_emit(buf, "%u\n", READ_ONCE(p->rotation));
}

static ssize_t rotation_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 rotation;

	if (kstrtou32(buf, 10, &rotation) || rotation > 270 || rotation % 90)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	/* Keep dimensions, stride, fbcon and existing mmap mappings stable. */
	if (rotation % 180 != p->rotation % 180) {
		mutex_unlock(&p->io_lock);
		return -EINVAL;
	}
	if (rotation != p->rotation) {
		WRITE_ONCE(p->rotation, rotation);
		co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	}
	mutex_unlock(&p->io_lock);
	return count;
}
static DEVICE_ATTR_RW(rotation);

static struct attribute *co5300fb_attrs[] = {
	&dev_attr_display_trace.attr,
	&dev_attr_update_hold.attr,
	&dev_attr_flush_stats.attr,
	&dev_attr_render_stats.attr,
	&dev_attr_panel_resume.attr,
	&dev_attr_panel_test.attr,
	&dev_attr_panel_test_stats.attr,
	&dev_attr_panel_te_off.attr,
	&dev_attr_panel_reinit.attr,
	&dev_attr_panel_reinit_draw.attr,
	&dev_attr_spi_freq_hz.attr,
	&dev_attr_rotation.attr,
	NULL,
};
ATTRIBUTE_GROUPS(co5300fb);

static void co5300fb_damage(struct fb_info *info, u32 first, u32 last,
			    unsigned long delay)
{
	struct co5300fb *p = info->par;
	unsigned long flags;

	if (first >= p->height)
		return;
	last = min(last, p->height - 1);
	spin_lock_irqsave(&p->damage_lock, flags);
	if (!p->stopped) {
		p->first = p->dirty ? min(p->first, first) : first;
		p->last = p->dirty ? max(p->last, last) : last;
		p->dirty = true;
		schedule_delayed_work(&info->deferred_work, delay);
	}
	spin_unlock_irqrestore(&p->damage_lock, flags);
}

static void co5300fb_damage_range(struct fb_info *info, off_t off, size_t len)
{
	if (len)
		co5300fb_damage(info, off / info->fix.line_length,
			       (off + len - 1) / info->fix.line_length,
			       info->fbdefio->delay);
}

static void co5300fb_damage_area(struct fb_info *info, u32 x, u32 y,
				 u32 width, u32 height)
{
	struct co5300fb *p = info->par;

	if (width && height && y < p->height)
		co5300fb_damage(info, y, y + min(height, p->height - y) - 1,
			       info->fbdefio->delay);
}

FB_GEN_DEFAULT_DEFERRED_SYSMEM_OPS(co5300fb,
				   co5300fb_damage_range,
				   co5300fb_damage_area)

static void co5300fb_deferred_io(struct fb_info *info, struct list_head *pages)
{
	struct co5300fb *p = info->par;
	struct fb_deferred_io_pageref *ref;
	unsigned long flags;
	u32 first, last, damage_first, damage_last;
	int ret;

	spin_lock_irqsave(&p->damage_lock, flags);
	if (p->stopped || (!p->dirty && list_empty(pages))) {
		spin_unlock_irqrestore(&p->damage_lock, flags);
		return;
	}
	first = p->dirty ? p->first : p->height;
	last = p->dirty ? p->last : 0;
	p->dirty = false;
	spin_unlock_irqrestore(&p->damage_lock, flags);
	/* mmap damage covers touched pages, not an unconditional full frame. */
	list_for_each_entry(ref, pages, list) {
		u32 off = ref->offset, end;

		if (off >= info->fix.smem_len)
			continue;
		end = min_t(u32, off + PAGE_SIZE, info->fix.smem_len);
		first = min(first, off / info->fix.line_length);
		last = max(last, (end - 1) / info->fix.line_length);
	}
	if (first >= p->height)
		return;
	damage_first = first;
	damage_last = last;
	/* The failing login trace has successful full clears followed only by
	 * partial cursor windows. Refresh the complete, shared screen_buffer by
	 * default so text, raw writes and mmap damage all reach the proven DMA
	 * window. Keep partial windows available for on-board A/B diagnosis. */
	if (!READ_ONCE(partial_updates)) {
		first = 0;
		last = p->height - 1;
	} else {
		/* Include the unchanged neighbour to keep start/extent even. */
		first &= ~1U;
		last = min(last | 1U, p->height - 1);
	}
	ret = co5300fb_flush(info, first, last, damage_first, damage_last);
	if (ret) {
		dev_err_ratelimited(&p->spi->dev,
				    "rows %u..%u transfer failed: %d\n", first, last, ret);
		co5300fb_damage(info, first, last, HZ);
	}
}

static int co5300fb_setcolreg(unsigned int reg, unsigned int red,
			     unsigned int green, unsigned int blue,
			     unsigned int transp, struct fb_info *info)
{
	struct co5300fb *p = info->par;

	if (reg >= ARRAY_SIZE(p->palette))
		return 1;
	p->palette[reg] = ((red >> 11) << 11) |
			 ((green >> 10) << 5) | (blue >> 11);
	return 0;
}

static int co5300fb_check_var(struct fb_var_screeninfo *var, struct fb_info *info)
{
	/* This is a fixed-size RGB565 surface; no panning or mode switching. */
	if (var->xres != info->var.xres || var->yres != info->var.yres ||
	    var->xres_virtual != var->xres || var->yres_virtual != var->yres ||
	    var->bits_per_pixel != 16 || var->xoffset || var->yoffset)
		return -EINVAL;
	var->red = info->var.red;
	var->green = info->var.green;
	var->blue = info->var.blue;
	var->transp = info->var.transp;
	return 0;
}

static void co5300fb_destroy(struct fb_info *info)
{
	struct co5300fb *p = info->par;

	vfree(info->screen_buffer);
	vfree(p->pixels);
	kfree(p->command);
	framebuffer_release(info);
}

static const struct fb_ops co5300fb_ops = {
	.owner = THIS_MODULE,
	FB_DEFAULT_DEFERRED_OPS(co5300fb),
	.fb_setcolreg = co5300fb_setcolreg,
	.fb_check_var = co5300fb_check_var,
	.fb_destroy = co5300fb_destroy,
};

/* Supplier override: records [command, length (0..255), delay-ms BE16, data].
 * Validate the entire sequence before sending any command.
 */
static int co5300fb_init_sequence(struct co5300fb *p)
{
	static const u8 defaults[] = {
		/* IDF explicitly selects MADCTL=00h (RGB, native axes). Rotation
		 * remains in software. Supplier order with TE disabled: 34h has
		 * no parameter; 35h=00h would enable vertical-blank TE output.
		 * Display On (0x29) follows this table.
		 */
		0x36, 1, 0, 0, 0x00,
		0xfe, 1, 0, 0, 0x00,
		0xc4, 1, 0, 0, 0x80,
		0x3a, 1, 0, 0, 0x55,
		0x34, 0, 0, 0,
		0x53, 1, 0, 0, 0x20,
		0x51, 1, 0, 0, 0xff,
		0x63, 1, 0, 0, 0xff,
		0x11, 0, 0x02, 0x58,
	};
	struct device *dev = &p->spi->dev;
	const u8 *seq = defaults;
	u8 *custom;
	int size = sizeof(defaults), i, len, ret;

	if (device_property_present(dev, "chipone,init-sequence")) {
		size = device_property_count_u8(dev, "chipone,init-sequence");
		if (size <= 0 || size > 4096)
			return -EINVAL;
		custom = devm_kmalloc(dev, size, GFP_KERNEL);
		if (!custom)
			return -ENOMEM;
		ret = device_property_read_u8_array(dev, "chipone,init-sequence",
						  custom, size);
		if (ret)
			return ret;
		seq = custom;
	}
	for (i = 0; i < size; i += 4 + seq[i + 1]) {
		if (size - i < 4 || size - i < 4 + seq[i + 1])
			return -EINVAL;
	}
	for (i = 0; i < size; i += 4 + len) {
		len = seq[i + 1];
		ret = co5300fb_command(p, seq[i], seq + i + 4, len);
		if (ret)
			return ret;
		if (seq[i + 2] || seq[i + 3])
			msleep((seq[i + 2] << 8) | seq[i + 3]);
	}
	return 0;
}

/* Exact probe reset and supplier sequence, also available for manual recovery. */
static int co5300fb_reset_and_init(struct co5300fb *p)
{
	int ret;
	msleep(1000);

	ret = gpiod_direction_output_raw(p->reset, 0);
	co5300fb_trace_reset(p, 0, ret);
	if (ret)
		return ret;
	usleep_range(10000, 11000);
	gpiod_set_raw_value_cansleep(p->reset, 1);
	co5300fb_trace_reset(p, 1, 0);
	if (!p->quiet_commands)
		dev_info(&p->spi->dev, "reset released, RST raw value=%d (want 1)\n",
			 gpiod_get_raw_value_cansleep(p->reset));
	msleep(150);
	ret = co5300fb_init_sequence(p);
	if (ret)
		return ret;
	return co5300fb_command(p, 0x29, NULL, 0);
}

static ssize_t panel_reinit_draw_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	bool quiet_commands;
	u32 request;
	int ret;

	if (kstrtou32(buf, 10, &request) || request != 1)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	/* The renderer uses preallocated buffers and cannot otherwise fail. */
	if (!info->screen_buffer || !p->pixels || !p->command) {
		ret = -ENODEV;
		goto out;
	}
	/* Replace any held direct pattern with the current framebuffer. Keep
	 * printk out of fbcon and retain the lock until full RAMWR completes.
	 * Do not defer the draw or enqueue a replacement on failure. */
	p->panel_test_active = false;
	p->panel_test_mode = 0;
	quiet_commands = p->quiet_commands;
	p->quiet_commands = true;
	ret = co5300fb_reset_and_init(p);
	if (!ret)
		ret = co5300fb_flush_locked(info, 0, p->height - 1, 'R', 0, p->height - 1);
	p->quiet_commands = quiet_commands;
out:
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}

static ssize_t panel_reinit_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct fb_info *info = spi_get_drvdata(to_spi_device(dev));
	struct co5300fb *p = info->par;
	u32 request;
	int ret;

	if (kstrtou32(buf, 10, &request) || request != 1)
		return -EINVAL;
	mutex_lock(&p->io_lock);
	/* Keep recovery printk out of the login framebuffer. */
	p->quiet_commands = true;
	ret = co5300fb_reset_and_init(p);
	p->quiet_commands = false;
	if (!ret && p->panel_test_active) {
		ret = co5300fb_panel_test_locked(info, p->panel_test_mode);
	} else {
		if (ret) {
			p->panel_test_active = false;
			p->panel_test_mode = 0;
		}
		co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	}
	mutex_unlock(&p->io_lock);
	return ret ? ret : count;
}

static int co5300fb_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct fb_info *info;
	struct co5300fb *p;
	int ret;

	info = framebuffer_alloc(sizeof(*p), dev);
	if (!info)
		return -ENOMEM;
	p = info->par;
	p->spi = spi;
	spin_lock_init(&p->damage_lock);
	mutex_init(&p->io_lock);
	/* Defaults are the C05300AF-51 module on this shield, landscape
	 * (502x410) via software rotation; DT properties
	 * (chipone,width/height/x-offset/y-offset) override them. */
	p->width = 502;
	p->height = 410;
	p->xoff = 0;
	p->yoff = 22;
	device_property_read_u32(dev, "chipone,width", &p->width);
	device_property_read_u32(dev, "chipone,height", &p->height);
	device_property_read_u32(dev, "chipone,x-offset", &p->xoff);
	device_property_read_u32(dev, "chipone,y-offset", &p->yoff);
	device_property_read_u32(dev, "rotation", &p->rotation);
	if (!p->width || !p->height || p->width > 512 || p->height > 512 ||
	    p->xoff > 65535 - p->width || p->yoff > 65535 - p->height ||
	    ((p->width | p->height | p->xoff | p->yoff) & 1) ||
	    p->rotation > 270 || p->rotation % 90) {
		ret = -EINVAL;
		goto fail;
	}
	if (p->rotation == 90 || p->rotation == 270)
		swap(p->width, p->height);
	spi->mode &= ~(SPI_CPOL | SPI_CPHA | SPI_LSB_FIRST);
	spi->mode |= SPI_TX_QUAD;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		goto fail;
	p->reset = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(p->reset)) {
		ret = dev_err_probe(dev, PTR_ERR(p->reset), "reset GPIO unavailable\n");
		goto fail;
	}
	p->command = kmalloc(259, GFP_KERNEL);
	/* GPSPI PIO reads this buffer directly; avoid a high-order allocation. */
	p->pixels = vzalloc(p->width * p->height * 2);
	info->fix = (struct fb_fix_screeninfo) {
		.id = "CO5300 QSPI", .type = FB_TYPE_PACKED_PIXELS,
		.visual = FB_VISUAL_TRUECOLOR, .accel = FB_ACCEL_NONE,
		.line_length = p->width * 2, .smem_len = p->width * p->height * 2,
	};
	info->screen_buffer = vmalloc_user(PAGE_ALIGN(info->fix.smem_len));
	if (!p->command || !p->pixels || !info->screen_buffer) {
		ret = -ENOMEM;
		goto fail;
	}
	/* Sysmem framebuffer: sys_imageblit/sys_fillrect (used by fbcon)
	 * and fb_sys_write (used by /dev/fb0 writes) draw through
	 * screen_base, and the core only treats the memory as virtual
	 * RAM when FBINFO_VIRTFB is set. Without the flag the core
	 * warns "framebuffer is not in virtual address space" and the
	 * draw goes nowhere, so the screen stays black even though the
	 * deferred-I/O row transfers succeed. screen_base and
	 * screen_buffer point at the same vmalloc memory. */
	info->screen_base = info->screen_buffer;
	info->flags = FBINFO_VIRTFB;
	info->screen_size = info->fix.smem_len;
	info->var = (struct fb_var_screeninfo) {
		.xres = p->width, .xres_virtual = p->width,
		.yres = p->height, .yres_virtual = p->height,
		.bits_per_pixel = 16,
		.red = { .offset = 11, .length = 5 },
		.green = { .offset = 5, .length = 6 },
		.blue = { .offset = 0, .length = 5 },
	};
	info->fbops = &co5300fb_ops;
	info->pseudo_palette = p->palette;
	p->defio.delay = max_t(unsigned long, 1, HZ / 25);
	p->defio.deferred_io = co5300fb_deferred_io;
	info->fbdefio = &p->defio;
	ret = fb_deferred_io_init(info);
	if (ret)
		goto fail;

	/* Reset pulse with RAW (physical) levels: the logical
	 * gpiod_set_value() path left RST at 0 V on this board (panel
	 * stuck in reset, init ignored, screen black) even though the
	 * GPIO is flagged ACTIVE LOW. Raw 0 = physical 0 V = reset
	 * asserted; raw 1 = physical 3.3 V = reset released. The
	 * readback below proves the release in dmesg. */
	/* Init sequence (supplier order, RGB565 3ah=55h, parameterless
	 * TE-off 34h on this board), then Display On. */
	ret = co5300fb_reset_and_init(p);
	if (ret)
		goto cleanup;
	spi_set_drvdata(spi, info);
	ret = register_framebuffer(info);
	if (ret)
		goto cleanup;
	co5300fb_damage(info, 0, p->height - 1, p->defio.delay);
	dev_info(dev, "fb%d: %ux%u RGB565 QSPI console at %u Hz (tiled single-window)\n",
		 info->node, p->width, p->height, spi->max_speed_hz);
	return 0;

cleanup:
	fb_deferred_io_cleanup(info);
fail:
	dev_err_probe(dev, ret, "CO5300 initialization failed\n");
	co5300fb_destroy(info);
	return ret;
}

static void co5300fb_remove(struct spi_device *spi)
{
	struct fb_info *info = spi_get_drvdata(spi);
	struct co5300fb *p = info->par;
	unsigned long flags;

	spin_lock_irqsave(&p->damage_lock, flags);
	p->stopped = true;
	spin_unlock_irqrestore(&p->damage_lock, flags);
	fb_deferred_io_cleanup(info);
	mutex_lock(&p->io_lock);
	co5300fb_command(p, 0x28, NULL, 0);
	mutex_unlock(&p->io_lock);
	/*
	 * unregister_framebuffer drops the registration reference and may
	 * invoke fb_destroy immediately. Do not access info afterwards.
	 */
	unregister_framebuffer(info);
}

static const struct of_device_id co5300fb_of_match[] = {
	{ .compatible = "chipone,co5300" },
	{ }
};
MODULE_DEVICE_TABLE(of, co5300fb_of_match);

static const struct spi_device_id co5300fb_ids[] = {
	{ "co5300", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, co5300fb_ids);

static struct spi_driver co5300fb_driver = {
	.driver = {
		.name = "co5300fb",
		.of_match_table = co5300fb_of_match,
		.dev_groups = co5300fb_groups,
	},
	.probe = co5300fb_probe,
	.remove = co5300fb_remove,
	.id_table = co5300fb_ids,
};
module_spi_driver(co5300fb_driver);
MODULE_DESCRIPTION("CO5300 QSPI AMOLED framebuffer console");
MODULE_LICENSE("GPL");
