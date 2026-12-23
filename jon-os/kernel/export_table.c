/*************************************************************************************//*
/
/ JON-STR 06-05-2026
/  - Centralized MOSL export table
/  - Each MOSL_EXPORT_SIG places a record in .mosl_exports linker section.
/  - At boot, Fool walks the section and calls sym_register + sym_set_sig
/    for every entry -- no manual REG_F()/S() needed.
/  - Fool-local static functions and shell wrappers export from fool.c.
/
*//*************************************************************************************/

#include "include/export.h"
#include "proc/document.h"

/* ---- headers for all exported functions ---- */

#include "video/console.h"
#include "video/cursor.h"
#include "video/canvas.h"
#include "video/compositor.h"
#include "video/wm.h"
#include "video/win_api.h"
#include "video/topbar.h"
#include "stdlib/stdio.h"
#include "stdlib/string.h"
#include "stdlib/stdlib.h"
#include "stdlib/memcpy_sse2.h"
#include "arch/idt.h"
#include "arch/pit.h"
#include "arch/rtc.h"
#include "arch/apic.h"
#include "arch/acpi.h"
#include "arch/smp.h"
#include "arch/tss.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "drivers/speaker.h"
#include "drivers/hda.h"
#include "drivers/serial.h"
#include "drivers/pci.h"
#include "mm/pmm.h"
#include "task/task.h"
#include "task/job.h"
#include "event/event.h"
#include "fs/fpfs.h"
#include "ui/ui.h"
#include "ui/ui_file_browser.h"
#include "lang/lang.h"
#include "panic.h"
#include "proc/fool.h"
#include "proc/paradise.h"
#include "codec/codec.h"
#include "gfx/sw_pbr_span.h"

/* functions without a dedicated header */
extern uint32_t get_framebuffer(void);
extern void     disasm(const char *name);

/* ======================================================================
   video/console
   ====================================================================== */
MOSL_EXPORT(con_init);
MOSL_EXPORT_SIG(con_clear, "() -> U0");
MOSL_EXPORT_SIG(con_putchar, "(u8 c) -> U0");
MOSL_EXPORT_SIG(con_puts, "(str s) -> U0");
MOSL_EXPORT_SIG(con_set_fg, "(u32 fg) -> U0");
MOSL_EXPORT_SIG(con_set_bg, "(u32 bg) -> U0");
MOSL_EXPORT(con_get_fg);
MOSL_EXPORT(con_get_bg);
MOSL_EXPORT_SIG(con_putchar_color, "(u8 c, u32 fg, u32 bg) -> U0");
MOSL_EXPORT_SIG(con_puts_color, "(str s, u32 fg) -> U0");
MOSL_EXPORT(con_get_cx);
MOSL_EXPORT(con_get_cy);
MOSL_EXPORT_SIG(con_set_cursor, "(u32 cx, u32 cy) -> U0");
MOSL_EXPORT(con_get_cols);
MOSL_EXPORT(con_get_rows);
MOSL_EXPORT(con_redraw_row_from);
MOSL_EXPORT(con_clear_row_from);
MOSL_EXPORT(con_caret_tick);
MOSL_EXPORT(con_set_reserved_top);
MOSL_EXPORT(con_bar_text);
MOSL_EXPORT_SIG(con_scroll_back, "(u32 lines) -> U0");
MOSL_EXPORT_SIG(con_scroll_fwd, "(u32 lines) -> U0");
MOSL_EXPORT(con_get_fb);
MOSL_EXPORT(con_get_pitch);
MOSL_EXPORT(con_get_screen_width);
MOSL_EXPORT(con_get_screen_height);
MOSL_EXPORT_SIG(fb_pixel, "(u32 x, u32 y, u32 argb) -> U0");
MOSL_EXPORT_SIG(fb_fill_rect, "(u32 x, u32 y, u32 w, u32 h, u32 argb) -> U0");

/* ======================================================================
   video/cursor
   ====================================================================== */
MOSL_EXPORT(cursor_init);
MOSL_EXPORT(cursor_update);

/* ======================================================================
   stdlib/stdio
   ====================================================================== */
MOSL_EXPORT_SIG(printf, "(str fmt, ...) -> U0");
MOSL_EXPORT_SIG(snprintf, "(ptr buf, u64 size, str fmt, ...) -> i32");
MOSL_EXPORT_SIG(cprintf, "(u32 fg, str fmt, ...) -> U0");

/* MOSL-callable vprintf/vsnprintf -- takes i64* from va_start, not C va_list */
MOSL_EXPORT_NAMED("vprintf", mosl_vprintf, (0));
MOSL_EXPORT_NAMED("vsnprintf", mosl_vsnprintf, (0));


/* ======================================================================
   stdlib/string
   ====================================================================== */
MOSL_EXPORT(memcpy);
MOSL_EXPORT_SIG(memcpy_sse2, "(ptr dst, ptr src, u64 n) -> U0");
MOSL_EXPORT(memmove);
MOSL_EXPORT(memset);
MOSL_EXPORT(memcmp);
MOSL_EXPORT(strlen);
MOSL_EXPORT(strcmp);
MOSL_EXPORT(strncmp);
MOSL_EXPORT(strcpy);
MOSL_EXPORT(strncpy);
MOSL_EXPORT(isspace);
MOSL_EXPORT(uint64_to_dec);
MOSL_EXPORT(reverse);
MOSL_EXPORT(itoa);
MOSL_EXPORT(utoa);

/* ======================================================================
   stdlib/stdlib
   ====================================================================== */
MOSL_EXPORT(mem_init);
MOSL_EXPORT_SIG(malloc, "(u64 size) -> ptr");
MOSL_EXPORT_SIG(calloc, "(u64 count, u64 size) -> ptr");
MOSL_EXPORT_SIG(realloc, "(ptr p, u64 size) -> ptr");
MOSL_EXPORT_SIG(free, "(ptr p) -> U0");
MOSL_EXPORT(heap_stats);
MOSL_EXPORT_SIG(srand, "(u32 seed) -> U0");
MOSL_EXPORT_SIG(rand, "() -> u32");

/* ======================================================================
   arch/idt
   ====================================================================== */
MOSL_EXPORT(idt_init);
MOSL_EXPORT(idt_set_gate);
MOSL_EXPORT(isr_init);
MOSL_EXPORT(irq_init);
MOSL_EXPORT(irq_install_handler);
MOSL_EXPORT(irq_uninstall_handler);
MOSL_EXPORT(irq_install_and_unmask);
MOSL_EXPORT(irq_bind_task);
MOSL_EXPORT(irq_unbind_task);
MOSL_EXPORT(irq_unmask_line);

/* ======================================================================
   arch/pit
   ====================================================================== */
MOSL_EXPORT(pit_init);
MOSL_EXPORT(pit_get_ticks);
MOSL_EXPORT(pit_get_hz);
MOSL_EXPORT(pit_get_uptime_secs);
MOSL_EXPORT(pit_get_uptime_ms);
MOSL_EXPORT(pit_wait);
MOSL_EXPORT(pit_sleep_ms);
MOSL_EXPORT(pit_read_counter);
MOSL_EXPORT(pit_timestamp_us);
MOSL_EXPORT(timer_add);
MOSL_EXPORT(timer_remove);
MOSL_EXPORT(timer_active_count);
MOSL_EXPORT(timer_nearest_ms);
MOSL_EXPORT(pit_enter_idle);
MOSL_EXPORT(pit_exit_idle);
MOSL_EXPORT(pit_cpu_usage);

/* ======================================================================
   arch/rtc
   ====================================================================== */
MOSL_EXPORT(rtc_read);

/* ======================================================================
   arch/apic
   ====================================================================== */
MOSL_EXPORT(apic_available);
MOSL_EXPORT(apic_init);
MOSL_EXPORT(apic_eoi);
MOSL_EXPORT(apic_timer_ticks_per_ms);
MOSL_EXPORT(apic_timer_start);
MOSL_EXPORT(apic_timer_stop);

/* ======================================================================
   arch/acpi
   ====================================================================== */
MOSL_EXPORT_SIG(acpi_find_table, "(str sig) -> ptr");

/* ======================================================================
   arch/smp
   ====================================================================== */
MOSL_EXPORT_SIG(smp_cpu_count, "() -> u32");
MOSL_EXPORT_SIG(smp_online_cpus, "() -> u32");
MOSL_EXPORT_SIG(cpu_has_sse2, "() -> i32");
MOSL_EXPORT_SIG(cpu_has_sse41, "() -> i32");
MOSL_EXPORT_SIG(cpu_has_avx, "() -> i32");
MOSL_EXPORT_SIG(cpu_has_avx2, "() -> i32");
MOSL_EXPORT_SIG(cpu_has_fma, "() -> i32");

/* ======================================================================
   arch/tss
   ====================================================================== */
MOSL_EXPORT(tss_init);
MOSL_EXPORT(tss_set_rsp0);

/* ======================================================================
   drivers/keyboard
   ====================================================================== */
MOSL_EXPORT(keyboard_init);
MOSL_EXPORT(keyboard_getchar);
MOSL_EXPORT(keyboard_get_event);
MOSL_EXPORT(keyboard_inject);
MOSL_EXPORT(keyboard_drain);
MOSL_EXPORT(keyboard_flush_state);

/* ======================================================================
   drivers/mouse
   ====================================================================== */
MOSL_EXPORT(mouse_init);
MOSL_EXPORT(mouse_get_x);
MOSL_EXPORT(mouse_get_y);

/* ======================================================================
   drivers/speaker
   ====================================================================== */
MOSL_EXPORT(speaker_on);
MOSL_EXPORT(speaker_off);
MOSL_EXPORT_SIG(speaker_beep, "(u32 freq, u32 ms) -> U0");

/* ======================================================================
   drivers/hda
   ====================================================================== */
MOSL_EXPORT(hda_play_wav);
MOSL_EXPORT(hda_stop);
MOSL_EXPORT(hda_is_playing);
MOSL_EXPORT(hda_set_volume);
MOSL_EXPORT(hda_get_volume);
MOSL_EXPORT(hda_set_mute);
MOSL_EXPORT(hda_get_mute);
MOSL_EXPORT(hda_stream_open);
MOSL_EXPORT(hda_stream_write);
MOSL_EXPORT(hda_stream_stop);
MOSL_EXPORT(hda_stream_queued_frames);
MOSL_EXPORT_SIG(hda_client_open,          "(u32 sample_rate, u16 bits, u16 channels, u32 buf_frames) -> i32");
MOSL_EXPORT_SIG(hda_client_write,         "(i32 handle, ptr data, u32 size) -> i32");
MOSL_EXPORT_SIG(hda_client_queued_frames, "(i32 handle) -> i32");
MOSL_EXPORT_SIG(hda_client_set_gain,      "(i32 handle, u32 gain_q8) -> i32");
MOSL_EXPORT_SIG(hda_client_close,         "(i32 handle) -> U0");
MOSL_EXPORT_SIG(hda_bus_active_clients,   "() -> u32");
MOSL_EXPORT_SIG(hda_bus_mix_block,        "(ptr out_lr, u32 frames) -> u32");
MOSL_EXPORT_SIG(hda_detach_for_task,      "(u32 task_id) -> U0");

/* ======================================================================
   drivers/pci + port I/O
   ====================================================================== */
MOSL_EXPORT(pci_find_device);
MOSL_EXPORT(pci_find_vid_did);
MOSL_EXPORT(pci_get_device_count);
MOSL_EXPORT(pci_get_device);
MOSL_EXPORT(pci_read_bar);
MOSL_EXPORT(pci_bar_size);
MOSL_EXPORT(pci_enable_bus_master);
MOSL_EXPORT(pci_read8);
MOSL_EXPORT(pci_read16);
MOSL_EXPORT(pci_read32);
MOSL_EXPORT_NAMED("pci_write16", pci_write16_user, (0));   /* gated by unsafe_raw_io */
MOSL_EXPORT_NAMED("pci_write32", pci_write32_user, (0));   /* gated by unsafe_raw_io */
MOSL_EXPORT_NAMED("unsafe_raw_io", raw_io_enable, "(i32 on) -> U0");
MOSL_EXPORT(io_in8);
MOSL_EXPORT(io_in16);
MOSL_EXPORT(io_in32);
MOSL_EXPORT(io_out8);
MOSL_EXPORT(io_out16);
MOSL_EXPORT(io_out32);

/* ======================================================================
   mm/pmm
   ====================================================================== */
MOSL_EXPORT(pmm_init);
MOSL_EXPORT(pmm_alloc);
MOSL_EXPORT(pmm_alloc_pages);
MOSL_EXPORT(pmm_alloc_pages_low32);
MOSL_EXPORT(pmm_free);
MOSL_EXPORT(pmm_free_bulk);
MOSL_EXPORT(pmm_free_pages);
MOSL_EXPORT(pmm_is_ram_range);

/* ======================================================================
   task
   ====================================================================== */
MOSL_EXPORT(task_init);
MOSL_EXPORT(task_create);
MOSL_EXPORT_SIG(task_yield, "() -> i32");
MOSL_EXPORT(task_exit);
MOSL_EXPORT(task_kill);
MOSL_EXPORT(task_current);
MOSL_EXPORT(task_self_id);
MOSL_EXPORT(task_is_alive);
MOSL_EXPORT(task_detach_console);
MOSL_EXPORT(task_count);
MOSL_EXPORT(task_find);
MOSL_EXPORT(task_find_child);
MOSL_EXPORT(task_get_root);
MOSL_EXPORT(task_sleep);
MOSL_EXPORT_SIG(task_sleep_us, "(u64 us) -> U0");
MOSL_EXPORT(task_sleep_until);
MOSL_EXPORT(task_wake_timer_add);
MOSL_EXPORT(task_events);
MOSL_EXPORT(task_argc);
MOSL_EXPORT(task_argv);
MOSL_EXPORT(task_dma_alloc_pages);
MOSL_EXPORT(task_dma_free_pages);
MOSL_EXPORT(task_register_hw_quiesce);
MOSL_EXPORT(task_clear_hw_quiesce);
MOSL_EXPORT_SIG(job_submit, "(u8 cpu_index, ptr fn, ptr arg) -> ptr");
MOSL_EXPORT_SIG(job_wait, "(ptr job) -> u64");
MOSL_EXPORT_SIG(job_is_done, "(ptr job) -> i32");

/* ======================================================================
   proc
   ====================================================================== */
MOSL_EXPORT(fool_entry);
MOSL_EXPORT(paradise_entry);
MOSL_EXPORT(topbar_entry);
MOSL_EXPORT(wm_entry);

/* ======================================================================
   event
   ====================================================================== */
MOSL_EXPORT(event_queue_init);
MOSL_EXPORT(event_post);
MOSL_EXPORT(event_poll);
MOSL_EXPORT(event_poll_mask);
MOSL_EXPORT(event_poll_key);
MOSL_EXPORT(event_inject_key);
MOSL_EXPORT(event_post_focused);
MOSL_EXPORT(event_get_focused);
MOSL_EXPORT(event_set_focused);
MOSL_EXPORT(event_post_wm);
MOSL_EXPORT(event_set_wm_task);
MOSL_EXPORT(event_get_wm_task);
MOSL_EXPORT(event_post_topbar);
MOSL_EXPORT(event_set_topbar_task);
MOSL_EXPORT(event_get_topbar_task);
MOSL_EXPORT(msg_post);
MOSL_EXPORT(msg_get);

/* ======================================================================
   panic
   ====================================================================== */
MOSL_EXPORT_SIG(panic, "(str msg) -> U0");
MOSL_EXPORT_SIG(isa_debug_exit, "(u64 code) -> U0");
MOSL_EXPORT_SIG(dbg_log, "(str s) -> U0");
MOSL_EXPORT(dbg_ring_read);
MOSL_EXPORT(dbg_ring_tail);
MOSL_EXPORT(dbg_ring_snapshot);

/* ======================================================================
   canvas
   ====================================================================== */
MOSL_EXPORT(canvas_create);
MOSL_EXPORT(canvas_destroy);
MOSL_EXPORT_SIG(canvas_pixel, "(ptr c, u32 x, u32 y, u32 argb) -> U0");
MOSL_EXPORT_SIG(canvas_fill_rect, "(ptr c, u32 x, u32 y, u32 w, u32 h, u32 argb) -> U0");
MOSL_EXPORT_SIG(canvas_clear, "(ptr c, u32 argb) -> U0");
MOSL_EXPORT(canvas_blit_scaled);
MOSL_EXPORT(canvas_read_pixel);
MOSL_EXPORT(canvas_get_w);
MOSL_EXPORT(canvas_get_h);
MOSL_EXPORT(canvas_glyph);
MOSL_EXPORT(canvas_resize);
MOSL_EXPORT_SIG(canvas_present, "(ptr c) -> U0");
MOSL_EXPORT(canvas_glyph_1x);
MOSL_EXPORT(canvas_text_1x);
MOSL_EXPORT(canvas_hline);
MOSL_EXPORT(canvas_vline);
MOSL_EXPORT_SIG(canvas_rect, "(ptr c, u32 x, u32 y, u32 w, u32 h, u32 argb) -> U0");
MOSL_EXPORT_SIG(canvas_text_px, "(ptr c, u32 px, u32 py, str s, u32 fg, u32 bg) -> U0");
MOSL_EXPORT(canvas_glyph_px);
MOSL_EXPORT(canvas_subview);
MOSL_EXPORT(canvas_subview_destroy);
MOSL_EXPORT(canvas_subview_clipped);
MOSL_EXPORT(canvas_blit_scaled_clipped);

/* ======================================================================
   compositor
   ====================================================================== */
MOSL_EXPORT(compositor_add);
MOSL_EXPORT(compositor_remove);
MOSL_EXPORT(compositor_stat_runs);
MOSL_EXPORT(canvas_new);
MOSL_EXPORT(canvas_free);
MOSL_EXPORT_SIG(blit_scaled_sse2, "(ptr dst, u32 dst_pitch, ptr src, u32 src_stride, u32 src_w, u32 src_h, u32 scale) -> U0");
MOSL_EXPORT_SIG(blit_stretch_u32, "(ptr dst, u32 dst_stride, u32 dst_w, u32 dst_h, ptr src, u32 src_stride, u32 src_w, u32 src_h) -> U0");
MOSL_EXPORT_SIG(fb_blit_scaled_direct, "(u32 dx, u32 dy, ptr src, u32 src_w, u32 src_h, u32 scale) -> U0");

/* ======================================================================
   wm
   ====================================================================== */
MOSL_EXPORT(wm_init);
MOSL_EXPORT(wm_create);
MOSL_EXPORT(wm_destroy);
MOSL_EXPORT(wm_destroy_for_task);
MOSL_EXPORT_SIG(wm_move, "(ptr win, u16 x, u16 y) -> U0");
MOSL_EXPORT_SIG(wm_resize, "(ptr win, u16 w, u16 h) -> U0");
MOSL_EXPORT_SIG(wm_focus, "(ptr win) -> U0");
MOSL_EXPORT(wm_find);
MOSL_EXPORT(wm_hit_test);
MOSL_EXPORT(wm_render_decorations);
MOSL_EXPORT(wm_get_focused);
MOSL_EXPORT(wm_maximize_toggle);
MOSL_EXPORT(wm_minimize);
MOSL_EXPORT(wm_restore);
MOSL_EXPORT_SIG(wm_set_always_on_top, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(wm_set_mouse_capture, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(wm_get_mouse_capture, "(ptr win) -> i32");
MOSL_EXPORT(wm_focus_next);
MOSL_EXPORT(wm_get_width);
MOSL_EXPORT(wm_get_height);
MOSL_EXPORT(wm_create_modal);
MOSL_EXPORT(wm_set_border);
MOSL_EXPORT(wm_last_dismissed_tid);

/* ======================================================================
   video/win_api
   ====================================================================== */
MOSL_EXPORT(win_current);
MOSL_EXPORT(win_create);
MOSL_EXPORT(win_open);
MOSL_EXPORT(win_canvas);
MOSL_EXPORT_SIG(win_resize, "(ptr win, u16 w, u16 h) -> U0");
MOSL_EXPORT_SIG(win_move, "(ptr win, u16 x, u16 y) -> U0");
MOSL_EXPORT_SIG(win_focus, "(ptr win) -> U0");
MOSL_EXPORT_SIG(win_set_always_on_top, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(win_set_mouse_capture, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(win_get_mouse_capture, "(ptr win) -> i32");
MOSL_EXPORT_SIG(win_set_border, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(win_destroy, "(ptr win) -> U0");
MOSL_EXPORT_SIG(win_destroy_id, "(u32 win_id) -> U0");
MOSL_EXPORT_SIG(win_set_title, "(ptr win, str title) -> U0");
MOSL_EXPORT(win_should_close);
MOSL_EXPORT(win_maximize);
MOSL_EXPORT(win_fullscreen);
MOSL_EXPORT_SIG(win_set_maximizable, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT_SIG(win_set_resizable, "(ptr win, i32 enabled) -> U0");
MOSL_EXPORT(win_create_modal);
MOSL_EXPORT(win_modal_result);
MOSL_EXPORT_SIG(win_confirm, "(str title, str message) -> i32");
MOSL_EXPORT_SIG(win_alert, "(str title, str message) -> U0");

/* ======================================================================
   video/win_text -- window-targeted text output
   ====================================================================== */
MOSL_EXPORT_NAMED("wprintf", win_printf, "(ptr win, str fmt, ...) -> U0");
MOSL_EXPORT_SIG(win_putchar, "(ptr win, u8 c) -> U0");
MOSL_EXPORT_SIG(win_puts, "(ptr win, str s) -> U0");
MOSL_EXPORT_SIG(win_clear, "(ptr win) -> U0");
MOSL_EXPORT_SIG(win_set_text_fg, "(ptr win, u32 fg) -> U0");
MOSL_EXPORT_SIG(win_set_text_bg, "(ptr win, u32 bg) -> U0");

/* ======================================================================
   fs/fpfs
   ====================================================================== */
MOSL_EXPORT(doc_use);
MOSL_EXPORT(doc_put);
MOSL_EXPORT(doc_get);
MOSL_EXPORT(doc_id);
MOSL_EXPORT(doc_kind);
MOSL_EXPORT(doc_show);
MOSL_EXPORT(doc_save);
MOSL_EXPORT(doc_open);
MOSL_EXPORT(doc_list);
MOSL_EXPORT(doc_play);
MOSL_EXPORT(doc_export);
MOSL_EXPORT(doc_import);
MOSL_EXPORT(fpfs_init);
MOSL_EXPORT(fpfs_set_read_only);
MOSL_EXPORT(fpfs_is_read_only);
MOSL_EXPORT(fpfs_mount_generation);
MOSL_EXPORT(fpfs_tx_begin);
MOSL_EXPORT(fpfs_tx_commit);
MOSL_EXPORT(fpfs_project_scope_enter);
MOSL_EXPORT(fpfs_project_scope_leave);
MOSL_EXPORT(fpfs_readdir);
MOSL_EXPORT(fpfs_find);
MOSL_EXPORT(fpfs_read);
MOSL_EXPORT(fpfs_create);
MOSL_EXPORT(fpfs_write);
MOSL_EXPORT(fpfs_save);
MOSL_EXPORT(fpfs_save_path_if);
MOSL_EXPORT(fpfs_write_at);
MOSL_EXPORT(fpfs_mkdir);
MOSL_EXPORT(fpfs_delete);
MOSL_EXPORT(fpfs_rename);
MOSL_EXPORT(fpfs_move);
MOSL_EXPORT(fpfs_resolve_path);
MOSL_EXPORT(fpfs_resolve_parent);
MOSL_EXPORT(fpfs_get_super);

/* ======================================================================
   font metrics
   ====================================================================== */
MOSL_EXPORT(font_cell_w);
MOSL_EXPORT(font_cell_h);
MOSL_EXPORT(font_scale_num);
MOSL_EXPORT(font_scale_den);

/* ======================================================================
   ui widgets
   ====================================================================== */
MOSL_EXPORT(ui_panel_init);
MOSL_EXPORT(ui_panel_alloc);
MOSL_EXPORT(ui_panel_free);
MOSL_EXPORT(ui_panel_add);
MOSL_EXPORT(ui_panel_handle_event);
MOSL_EXPORT(ui_panel_draw);
MOSL_EXPORT(ui_panel_focus_next);
MOSL_EXPORT(ui_panel_focus_prev);
MOSL_EXPORT(ui_label_init);
MOSL_EXPORT(ui_label_set_text);
MOSL_EXPORT(ui_button_init);
MOSL_EXPORT(ui_button_set_text);
MOSL_EXPORT(ui_textinput_init);
MOSL_EXPORT(ui_listbox_init);
MOSL_EXPORT(ui_textinput_set_text);
MOSL_EXPORT(ui_textinput_get_text);
MOSL_EXPORT(ui_listbox_set_items);
MOSL_EXPORT(ui_listbox_get_selected);
MOSL_EXPORT(ui_checkbox_init);
MOSL_EXPORT(ui_checkbox_is_checked);
MOSL_EXPORT(ui_checkbox_set_checked);
MOSL_EXPORT(ui_slider_init);
MOSL_EXPORT(ui_slider_set_range);
MOSL_EXPORT(ui_slider_set_value);
MOSL_EXPORT(ui_slider_get_value);
MOSL_EXPORT(ui_slider_set_label);
MOSL_EXPORT(ui_slider_set_callback);
MOSL_EXPORT(ui_widget_alloc);
MOSL_EXPORT(ui_widget_free);
MOSL_EXPORT(ui_file_browser_modal);

/* ======================================================================
   lang symbol / doc reflection
   ====================================================================== */
MOSL_EXPORT(lang_get_root_ht);
MOSL_EXPORT(hash_find);
MOSL_EXPORT(hash_prefix_match);
MOSL_EXPORT(sig_render);
MOSL_EXPORT(lang_list_symbols);
MOSL_EXPORT(lang_describe_symbol);

/* ======================================================================
   codec
   ====================================================================== */
MOSL_EXPORT_SIG(codec_zlib_inflate, "(u8* src, u32 src_len, u8* dst, u32 dst_cap, u32* out_len) -> i32");
MOSL_EXPORT_SIG(codec_decode_png,   "(u8* data, u32 len, u32** out_px, u32* out_w, u32* out_h) -> i32");
MOSL_EXPORT_SIG(codec_decode_jpg,   "(u8* data, u32 len, u32** out_px, u32* out_w, u32* out_h) -> i32");
MOSL_EXPORT_SIG(codec_decode_mp3,   "(u8* data, u32 len, i16** out_pcm, u32* out_frames, u32* out_rate, u16* out_ch) -> i32");
MOSL_EXPORT_SIG(codec_decode_ogg,   "(u8* data, u32 len, i16** out_pcm, u32* out_frames, u32* out_rate, u16* out_ch) -> i32");

/* ======================================================================
   gfx (stateless SSE2 span kernels)
   ====================================================================== */
MOSL_EXPORT_SIG(sw_pbr_tri_hdr,     "(ptr desc, ptr tri) -> i32");
MOSL_EXPORT_SIG(sw_pbr_tri_classic, "(ptr desc, ptr tri) -> i32");

/* ======================================================================
   misc
   ====================================================================== */
MOSL_EXPORT(get_framebuffer);
MOSL_EXPORT_SIG(disasm, "(str name) -> U0");
