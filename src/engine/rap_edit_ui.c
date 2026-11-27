/* ==============================================================================
 * SCRIPT      : src/engine/rap_edit_ui.c
 * RÉVISION    : Rev 4.7 (System Help Path Resolution & User Fallback)
 * PROJET      : RAP-EDIT / RAPTOR DEFENSE COMPANION
 * INTÉGRATION : Résolution multi-chemins du fichier d'aide rap_help.txt
 *               (RAP_HELP_SYS_PATH, /usr/local/share/doc/rap-edit,
 *               ~/.local/share/doc/rap-edit) avec repli local doc/rap_help.txt.
 *               Maintien strict de l'architecture 0-heap BSS et zéro warning GCC.
 * FONCTIONS   :
 *   1. rap_ui_buf_append (Concaténation bornée dans le tampon BSS)
 *   2. rap_ui_buf_append_str (Concaténation rapide de chaînes statiques)
 *   3. rap_ui_is_comment_line (Détection déterministe d'une ligne de commentaire)
 *   4. rap_ui_update_dimensions (Interrogation des dimensions TTY via ioctl)
 *   5. rap_ui_render_screen (Rendu coordonné avec affichage UTF-8, ^M et ^@)
 *   6. rap_ui_load_help_file (Chargement BSS multi-chemins et expansion couleur)
 *   7. rap_ui_index_help_lines (Indexation statique et décapage des \r résiduels)
 *   8. rap_ui_show_help_screen (Boucle du pager interactif avec positionnement absolu)
 * ============================================================================== */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

#include "rap_edit_types.h"
#include "rap_edit_config.h"
#include "rap_edit_hud.h"
#include "rap_edit_ops.h"
#include "rap_edit_term.h"

#ifndef RAP_HELP_SYS_PATH
#define RAP_HELP_SYS_PATH "/usr/local/share/doc/rap-edit/rap_help.txt"
#endif

#define RAP_FRAME_BUF_SIZE (32 * 1024)
static char s_frame_buf[RAP_FRAME_BUF_SIZE];
static uint32_t s_frame_len = 0;

/* Tampons statiques BSS pour le pager d'aide (0-heap) */
#define RAP_HELP_RAW_SIZE      8192
#define RAP_HELP_RENDER_SIZE   16384
#define RAP_HELP_MAX_LINES     512

static char     s_help_raw[RAP_HELP_RAW_SIZE];
static char     s_help_rendered[RAP_HELP_RENDER_SIZE];
static uint32_t s_help_line_offsets[RAP_HELP_MAX_LINES];
static uint16_t s_help_line_lengths[RAP_HELP_MAX_LINES];
static uint32_t s_help_total_lines = 0;

/* 1. Concaténation bornée */
static void rap_ui_buf_append(const char *str, size_t len) {
    if (s_frame_len + len >= RAP_FRAME_BUF_SIZE) return;
    memcpy(&s_frame_buf[s_frame_len], str, len);
    s_frame_len += (uint32_t)len;
}

/* 2. Concaténation rapide */
static void rap_ui_buf_append_str(const char *str) {
    rap_ui_buf_append(str, strlen(str));
}

/* 3. Détection des lignes de commentaire */
static bool rap_ui_is_comment_line(const rap_context_t *ctx, uint32_t line_index) {
    if (!ctx || line_index >= ctx->total_lines) return false;

    uint32_t offset = ctx->lines[line_index].offset;
    uint16_t len    = ctx->lines[line_index].length;

    for (uint16_t k = 0; k < len; ++k) {
        unsigned char ch = ctx->raw_buffer[offset + k];
        if (ch == ' ' || ch == '\t') continue;

        if (ch == '#' || ch == ';') {
            return true;
        }
        if (ch == '/' && (k + 1 < len) && ctx->raw_buffer[offset + k + 1] == '/') {
            return true;
        }
        return false;
    }
    return false;
}

/* 4. Dimensions TTY */
void rap_ui_update_dimensions(rap_context_t *ctx) {
    if (!ctx) return;
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 20 && ws.ws_row > 5) {
        ctx->term_cols = (int)ws.ws_col;
        ctx->term_rows = (int)ws.ws_row;
    } else {
        ctx->term_cols = 80;
        ctx->term_rows = 24;
    }
}

/* 5. Rendu principal de l'éditeur */
void rap_ui_render_screen(rap_context_t *ctx) {
    if (!ctx) return;

    rap_ui_update_dimensions(ctx);
    rap_ops_clamp_cursor(ctx);

    const int reserved_rows = 3;
    int edit_area_height = ctx->term_rows - reserved_rows;
    if (edit_area_height < 1) edit_area_height = 1;

    if (ctx->cursor_row < ctx->viewport_top) {
        ctx->viewport_top = ctx->cursor_row;
    }
    if (ctx->cursor_row >= ctx->viewport_top + (uint32_t)edit_area_height) {
        ctx->viewport_top = ctx->cursor_row - (uint32_t)edit_area_height + 1;
    }

    const int margin_cols = 8;
    int max_text_cols = ctx->term_cols - margin_cols - 1;
    if (max_text_cols < 1) max_text_cols = 1;

    uint32_t cursor_vcol = 0;
    if (ctx->total_lines > 0 && ctx->cursor_row < ctx->total_lines) {
        uint32_t cur_line_off = ctx->lines[ctx->cursor_row].offset;
        uint16_t cur_line_len = ctx->lines[ctx->cursor_row].length;
        uint32_t target_byte  = ctx->cursor_col;
        if (target_byte > cur_line_len) target_byte = cur_line_len;

        uint32_t bi = 0;
        while (bi < target_byte) {
            unsigned char lead = ctx->raw_buffer[cur_line_off + bi];
            uint32_t ulen = rap_utf8_char_len(lead);
            if (bi + ulen > cur_line_len) ulen = 1;
            bi += ulen;
            cursor_vcol++;
        }
    }

    if (cursor_vcol < ctx->viewport_left) {
        ctx->viewport_left = cursor_vcol;
    }
    if (cursor_vcol >= ctx->viewport_left + (uint32_t)max_text_cols) {
        ctx->viewport_left = cursor_vcol - (uint32_t)max_text_cols + 1;
    }

    s_frame_len = 0;
    rap_ui_buf_append_str("\033[?25l");

    rap_hud_render_to_buf(ctx, s_frame_buf, &s_frame_len, sizeof(s_frame_buf));

    char num_buf[32];
    char pos_buf[16];

    uint32_t sel_min_row = ctx->sel_start_row, sel_max_row = ctx->cursor_row;
    uint32_t sel_min_col = ctx->sel_start_col, sel_max_col = ctx->cursor_col;

    if (ctx->is_selecting) {
        if (sel_min_row > sel_max_row || (sel_min_row == sel_max_row && sel_min_col > sel_max_col)) {
            uint32_t tmp_r = sel_min_row; sel_min_row = sel_max_row; sel_max_row = tmp_r;
            uint32_t tmp_c = sel_min_col; sel_min_col = sel_max_col; sel_max_col = tmp_c;
        }
    }

    for (int i = 0; i < edit_area_height; ++i) {
        int physical_row = 3 + i;
        uint32_t line_index = ctx->viewport_top + (uint32_t)i;

        int plen = snprintf(pos_buf, sizeof(pos_buf), "\033[%d;1H", physical_row);
        rap_ui_buf_append(pos_buf, (size_t)plen);

        if (line_index < ctx->total_lines) {
            int nlen = snprintf(num_buf, sizeof(num_buf), RAP_ANSI_BOLD "%5u | " RAP_ANSI_RESET, line_index + 1);
            rap_ui_buf_append(num_buf, (size_t)nlen);

            uint32_t offset = ctx->lines[line_index].offset;
