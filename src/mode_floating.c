// SPDX-License-Identifier: GPL-3.0-only

#include "config.h"
#include "log.h"
#include "mode.h"
#include "screencopy.h"
#include "state.h"
#include "target_detection.h"
#include "utils.h"
#include "utils_cairo.h"

#include <cairo.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

#define MIN_SUB_AREA_SIZE (25 * 50)

static void get_areas_from_stdin(struct floating_mode_state *ms) {
    size_t       areas_cap   = 256;
    struct rect *areas       = malloc(sizeof(struct rect) * areas_cap);
    int          areas_count = 0;
    char        *buf         = NULL;
    size_t       buf_n       = 0;

    while (getline(&buf, &buf_n, stdin) >= 0) {
        if (areas_count >= areas_cap) {
            areas_cap *= 2;
            areas      = realloc(areas, sizeof(struct rect) * areas_cap);
        }

        struct rect *curr_area     = &areas[areas_count];
        int          matched_count = sscanf(
            buf, "%dx%d+%d+%d", &curr_area->w, &curr_area->h, &curr_area->x,
            &curr_area->y
        );
        if (matched_count < 4) {
            LOG_ERR("Error parsing '%s'. Skipping.", buf);
            continue;
        }

        areas_count++;
    }

    free(buf);

    LOG_INFO("Got %d areas.", areas_count);

    ms->areas     = areas;
    ms->num_areas = areas_count;
}

#if OPENCV_ENABLED

static void get_area_from_screenshot(
    struct state *state, struct floating_mode_state *ms, struct rect area
) {
    // This is so that we don't capture window borders.
    area.x += 1;
    area.y += 1;
    area.h -= 2;
    area.w -= 2;

    struct scrcpy_buffer    *scrcpy_buffer = query_screenshot(state, area);
    enum wl_output_transform output_transform =
        state->current_output->transform;
    ms->num_areas = compute_target_from_img_buffer(
        scrcpy_buffer->data, scrcpy_buffer->height, scrcpy_buffer->width,
        scrcpy_buffer->stride, scrcpy_buffer->format, output_transform, area,
        &ms->areas
    );
    destroy_scrcpy_buffer(scrcpy_buffer);
}

#endif

void *floating_mode_enter(struct state *state, struct rect area) {
    struct floating_mode_state *ms = malloc(sizeof(*ms));

    ms->label_symbols =
        label_symbols_from_str(state->config.mode_floating.label_symbols);

    if (ms->label_symbols == NULL) {
        ms->areas           = NULL;
        ms->label_selection = NULL;
        state->running      = false;
        return ms;
    }

    switch (state->config.mode_floating.source) {
    case FLOATING_MODE_SOURCE_STDIN:
        get_areas_from_stdin(ms);
        break;
    case FLOATING_MODE_SOURCE_DETECT:
#if OPENCV_ENABLED
        get_area_from_screenshot(state, ms, area);
#else
        // This should not happen as the value is checked when loading the
        // configuration.
        LOG_ERR("Binary not built with OpenCV support.");
        exit(1);
#endif
        break;
    }

    ms->label_selection = label_selection_new(ms->label_symbols, ms->num_areas);

    ms->label_font_face = cairo_toy_font_face_create(
        state->config.mode_floating.label_font_family, CAIRO_FONT_SLANT_NORMAL,
        CAIRO_FONT_WEIGHT_NORMAL
    );

    return ms;
}

void floating_mode_reenter(struct state *state, void *mode_state) {
    struct floating_mode_state *ms = mode_state;
    label_selection_back(ms->label_selection);
}

static bool floating_mode_key(
    struct state *state, void *mode_state, xkb_keysym_t keysym, char *text
) {
    struct floating_mode_state *ms = mode_state;

    switch (keysym) {
    case XKB_KEY_BackSpace:
        return label_selection_back(ms->label_selection) != 0;

    case XKB_KEY_Escape:
        state->running = false;
        break;
    default:;
        int symbol_idx = label_symbols_find_idx(ms->label_symbols, text);
        if (symbol_idx < 0) {
            return false;
        }

        label_selection_append(ms->label_selection, symbol_idx);

        int idx = label_selection_to_idx(ms->label_selection);
        if (idx >= 0) {
            enter_next_mode(state, ms->areas[idx]);
        }
        return true;
    }

    return false;
}

static void rounded_rectangle(
    cairo_t *cairo, double x, double y, double w, double h, double radius
) {
    radius = fmin(radius, fmin(w, h) / 2);

    cairo_new_sub_path(cairo);
    cairo_arc(cairo, x + w - radius, y + radius, radius, -M_PI / 2, 0);
    cairo_arc(cairo, x + w - radius, y + h - radius, radius, 0, M_PI / 2);
    cairo_arc(cairo, x + radius, y + h - radius, radius, M_PI / 2, M_PI);
    cairo_arc(cairo, x + radius, y + radius, radius, M_PI, 3 * M_PI / 2);
    cairo_close_path(cairo);
}

static void render_label(
    cairo_t *cairo, struct mode_floating_config *config,
    struct floating_mode_state *ms, label_selection_t *curr_label,
    struct rect a, bool label_box
) {
    int  label_str_max_len = label_selection_str_max_len(curr_label) + 1;
    char label_selected_str[label_str_max_len];
    char label_unselected_str[label_str_max_len];

    const double font_size =
        compute_relative_font_size(&config->label_font_size, a.h);
    cairo_set_font_size(cairo, font_size);
    cairo_text_extents_t te_all;
    label_selection_str(curr_label, label_selected_str);
    cairo_text_extents(cairo, label_selected_str, &te_all);

    label_selection_str_split(
        curr_label, label_selected_str, label_unselected_str,
        ms->label_selection->next
    );

    cairo_text_extents_t te_selected, te_unselected;
    cairo_text_extents(cairo, label_selected_str, &te_selected);
    cairo_text_extents(cairo, label_unselected_str, &te_unselected);

    const bool left =
        config->label_position == FLOATING_MODE_LABEL_POSITION_LEFT;

    // The space between the label and its box, or the edge of the region.
    const double pad_x = round(font_size * .3);
    const double pad_y = round(font_size * .15);

    double text_x =
        left
            ? a.x + pad_x
            : a.x + (a.w - te_selected.x_advance - te_unselected.x_advance) / 2;
    double text_y = a.y + (int)((a.h + te_all.height) / 2);

    if (label_box) {
        // Every box gets the same height: from the top of a tall letter to
        // the bottom of a low one, or more if the label itself needs it.
        cairo_text_extents_t te_ref;
        cairo_text_extents(cairo, "dg", &te_ref);
        const double top    = fmin(te_ref.y_bearing, te_all.y_bearing);
        const double bottom = fmax(
            te_ref.y_bearing + te_ref.height, te_all.y_bearing + te_all.height
        );

        const double box_w =
            ceil(te_selected.x_advance + te_unselected.x_advance) + 2 * pad_x;
        const double box_h = ceil(bottom - top) + 2 * pad_y;
        const double box_x = left ? a.x : round(a.x + (a.w - box_w) / 2);
        const double box_y = round(a.y + (a.h - box_h) / 2);

        cairo_set_operator(cairo, CAIRO_OPERATOR_OVER);
        rounded_rectangle(cairo, box_x, box_y, box_w, box_h, 3);
        cairo_set_source_u32(cairo, config->label_bg_color);
        cairo_fill(cairo);

        // The border runs half a pixel inside the box.
        if (box_w > 1 && box_h > 1) {
            rounded_rectangle(
                cairo, box_x + .5, box_y + .5, box_w - 1, box_h - 1, 2.5
            );
            cairo_set_source_u32(cairo, config->label_border_color);
            cairo_set_line_width(cairo, 1);
            cairo_stroke(cairo);
        }

        text_x = box_x + pad_x;
        text_y = box_y + pad_y - top;
    }

    cairo_move_to(cairo, text_x, text_y);
    cairo_set_operator(cairo, CAIRO_OPERATOR_OVER);
    cairo_set_source_u32(cairo, config->label_select_color);
    cairo_show_text(cairo, label_selected_str);
    cairo_set_source_u32(cairo, config->label_color);
    cairo_show_text(cairo, label_unselected_str);
}

void floating_mode_render(
    struct state *state, void *mode_state, cairo_t *cairo
) {
    struct floating_mode_state  *ms     = mode_state;
    struct mode_floating_config *config = &state->config.mode_floating;

    label_selection_t *curr_label =
        label_selection_new(ms->label_symbols, ms->num_areas);
    label_selection_set_from_idx(curr_label, 0);

    // A box is drawn behind each label when it has a visible color.
    const bool label_box = (config->label_bg_color & 0xff) != 0 ||
                           (config->label_border_color & 0xff) != 0;

    cairo_set_font_face(cairo, ms->label_font_face);

    cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_u32(cairo, config->unselectable_bg_color);
    cairo_paint(cairo);

    cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
    for (int i = 0; i < ms->num_areas; i++) {
        const bool selectable =
            label_selection_is_included(curr_label, ms->label_selection);

        if (selectable) {
            struct rect a = ms->areas[i];
            cairo_set_source_rgba(cairo, 0, 0, 0, 0);
            cairo_rectangle(cairo, a.x, a.y, a.w, a.h);
            cairo_fill(cairo);
        }

        label_selection_incr(curr_label);
    }

    label_selection_set_from_idx(curr_label, 0);
    for (int i = 0; i < ms->num_areas; i++) {
        struct rect a = ms->areas[i];

        const bool selectable =
            label_selection_is_included(curr_label, ms->label_selection);

        if (selectable) {
            cairo_set_operator(cairo, CAIRO_OPERATOR_OVER);
            cairo_set_source_u32(cairo, config->selectable_bg_color);
            cairo_rectangle(cairo, a.x, a.y, a.w, a.h);
            cairo_fill(cairo);

            cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
            cairo_set_source_u32(cairo, config->selectable_border_color);
            cairo_rectangle(cairo, a.x + .5, a.y + .5, a.w - 1, a.h - 1);
            cairo_set_line_width(cairo, 1);
            cairo_stroke(cairo);

            if (!label_box) {
                render_label(cairo, config, ms, curr_label, a, false);
            }
        }

        label_selection_incr(curr_label);
    }

    // The label boxes come after all the regions, so that no region is drawn
    // over the box of another one.
    if (label_box) {
        label_selection_set_from_idx(curr_label, 0);
        for (int i = 0; i < ms->num_areas; i++) {
            if (label_selection_is_included(curr_label, ms->label_selection)) {
                render_label(cairo, config, ms, curr_label, ms->areas[i], true);
            }

            label_selection_incr(curr_label);
        }
    }

    label_selection_free(curr_label);
}

void floating_mode_free(void *mode_state) {
    struct floating_mode_state *ms = mode_state;
    free(ms->areas);
    cairo_font_face_destroy(ms->label_font_face);
    label_selection_free(ms->label_selection);
    label_symbols_free(ms->label_symbols);
    free(ms);
}

static void floating_mode_restart(struct state *state, void *mode_state) {
    struct floating_mode_state *ms = mode_state;
    label_selection_clear(ms->label_selection);
}

struct mode_interface floating_mode_interface = {
    .name    = "floating",
    .enter   = floating_mode_enter,
    .reenter = floating_mode_reenter,
    .key     = floating_mode_key,
    .render  = floating_mode_render,
    .free    = floating_mode_free,
    .restart = floating_mode_restart,
};
