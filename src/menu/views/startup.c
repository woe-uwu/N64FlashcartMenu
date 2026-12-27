#include "utils/fs.h"
#include "../../flashcart/flashcart.h"
#include "../png_decoder.h"
#include "../shadow_cpak.h"
#include "views.h"
#include <stdlib.h>
#include <string.h>

#define MENU_SPLASH_FILE "splash.png"
#define MENU_SPLASH_DURATION_MS 10000

static bool splash_image_loading;
static bool splash_image_loaded;
static bool splash_image_failed;
static surface_t *splash_image;
static uint64_t splash_start_ticks;

static void splash_callback (png_err_t err, surface_t *decoded_image, void *callback_data) {
    (void) callback_data;

    splash_image_loading = false;
    if (err == PNG_OK && decoded_image != NULL) {
        splash_image = decoded_image;
        splash_image_loaded = true;
    } else {
        splash_image_failed = true;
    }
}

static void splash_deinit (void) {
    if (splash_image_loading) {
        png_decoder_abort();
        splash_image_loading = false;
    }

    if (splash_image) {
        surface_free(splash_image);
        free(splash_image);
        splash_image = NULL;
    }
}

static void draw (menu_t *menu, surface_t *d) {
    rdpq_attach_clear(d, NULL);

    if (splash_image_loaded) {
        uint16_t x = (d->width > splash_image->width) ? ((d->width - splash_image->width) / 2) : 0;
        uint16_t y = (d->height > splash_image->height) ? ((d->height - splash_image->height) / 2) : 0;

        rdpq_mode_push();
            rdpq_set_mode_copy(false);
            rdpq_tex_blit(splash_image, x, y, NULL);
        rdpq_mode_pop();
    } else {
        ui_components_background_draw();

        rdpq_textparms_t title_textparms = {
            .width = d->width,
            .height = 24,
            .align = ALIGN_CENTER,
            .wrap = WRAP_NONE
        };

        rdpq_text_print(&title_textparms, FNT_DEFAULT, 0, d->height / 2 - 18, "N64FlashcartMenu");
        rdpq_text_print(&title_textparms, FNT_DEFAULT, 0, d->height / 2 + 8, "Loading...");
    }

    rdpq_detach_show();
}

static void splash_load (menu_t *menu) {
    splash_image_loading = false;
    splash_image_loaded = false;
    splash_image_failed = false;
    splash_image = NULL;
    splash_start_ticks = get_ticks_ms();

    path_t *path = path_init(menu->storage_prefix, "menu");
    path_push(path, MENU_SPLASH_FILE);

    if (file_exists(path_get(path))) {
        png_err_t err = png_decoder_start(path_get(path), 640, 480, splash_callback, menu);
        if (err == PNG_OK) {
            splash_image_loading = true;
        } else {
            splash_image_failed = true;
        }
    } else {
        splash_image_failed = true;
    }

    path_free(path);
}

static void finish_startup (menu_t *menu) {
#ifdef FEATURE_AUTOLOAD_ROM_ENABLED
    // FIXME: rather than use a controller button, would it be better to use the cart button?
    JOYPAD_PORT_FOREACH (port) {
        joypad_poll();
        joypad_buttons_t b_held = joypad_get_buttons_held(port);

        if (menu->settings.rom_autoload_enabled && b_held.start) {
            menu->settings.rom_autoload_enabled = false;
            // set_autoload_type() frees these, so they stay heap strings.
            free(menu->settings.rom_autoload_path);
            menu->settings.rom_autoload_path = strdup("");
            free(menu->settings.rom_autoload_filename);
            menu->settings.rom_autoload_filename = strdup("");
            settings_save(&menu->settings);
        }
    }
    if (menu->settings.rom_autoload_enabled) {
        menu->browser.directory = path_init(menu->storage_prefix, menu->settings.rom_autoload_path);
        menu->load.rom_path = path_clone_push(menu->browser.directory, menu->settings.rom_autoload_filename);
        menu->load_pending.rom_file = true;
        menu->next_mode = MENU_MODE_LOAD_ROM;

        return;
    }
#endif

    if (menu->settings.first_run) {
        menu->settings.first_run = false;
        settings_save(&menu->settings);
        menu->next_mode = MENU_MODE_CREDITS;
    } else {
        menu->next_mode = MENU_MODE_BROWSER;
    }
}

static char low_space_warning[256];
#define SHADOW_CPAK_RECOVERY_MAX_ATTEMPTS 30

static void draw_shadow_cpak_progress(float progress, const char *operation) {
    surface_t *display = progress >= 1.0f ? display_get() : display_try_get();
    if (display) {
        rdpq_attach(display, NULL);
        ui_components_background_draw();
        ui_components_loader_draw(progress, operation);
        rdpq_detach_show();
    }
}

void view_startup_init (menu_t *menu) {
    if (flashcart_has_input_voltage()) {
        uint16_t input_voltage_mv;

        if (flashcart_get_input_voltage(&input_voltage_mv) == FLASHCART_OK && input_voltage_mv < 3000) {
            menu_show_error(menu, "ERROR: Low voltage detected\n\n"
                                  "The flashcart reports an input voltage less than 3.0V.\n"
                                  "\n"
                                  "COMMON CAUSES:\n"
                                  "- Faulty power supply\n"
                                  "- Clone Flashcart modifications."
                                  );
            return;
        }
    }

    if (menu->settings.shadow_cpak_enabled ||
        shadow_cpak_recovery_pending(menu->storage_prefix)) {
        shadow_cpak_err_t shadow_err = SHADOW_CPAK_OK;
        for (int attempt = 0; attempt < SHADOW_CPAK_RECOVERY_MAX_ATTEMPTS; attempt++) {
            joypad_poll();
            shadow_err = shadow_cpak_finish(menu->storage_prefix, draw_shadow_cpak_progress);
            if (shadow_err != SHADOW_CPAK_ERR_RECOVERY_NO_PAK) {
                break;
            }
            wait_ms(16);
        }
        if (shadow_err != SHADOW_CPAK_OK) {
            menu_show_error(menu, shadow_cpak_error_message(shadow_err));
            return;
        }
    }

    uint64_t total_bytes;
    uint64_t free_bytes;
    if (filesystem_capacity(&total_bytes, &free_bytes) &&
        free_bytes < LOW_SD_SPACE_THRESHOLD_BYTES) {
        snprintf(
            low_space_warning,
            sizeof(low_space_warning),
            "WARNING: Low SD card space\n\n"
            "Free space: %lu MiB\n"
            "Total size: %lu MiB\n\n"
            "Save writeback and file creation may fail.\n"
            "Remove unused files and restart the menu.",
            (unsigned long)(free_bytes / (1024u * 1024u)),
            (unsigned long)(total_bytes / (1024u * 1024u))
        );
        menu_show_error(menu, low_space_warning);
        return;
    }

    splash_load(menu);
}

void view_startup_display (menu_t *menu, surface_t *display) {
    bool skip_splash = false;

    JOYPAD_PORT_FOREACH (port) {
        joypad_buttons_t pressed = joypad_get_buttons_pressed(port);
        if (pressed.raw != 0) {
            skip_splash = true;
        }
    }

    draw(menu, display);

    if (skip_splash) {
        splash_deinit();
        finish_startup(menu);
        return;
    }

    if (splash_image_loaded || splash_image_failed) {
        uint64_t elapsed = get_ticks_ms() - splash_start_ticks;
        if (elapsed >= MENU_SPLASH_DURATION_MS) {
            splash_deinit();
            finish_startup(menu);
        }
    }
}
