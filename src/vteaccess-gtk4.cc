/*
 * Copyright © 2024 Christian Hergert
 * Copyright © 2002,2003 Red Hat, Inc.
 *
 * This library is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as published
 * by the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this library.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "config.h"

#include "vteinternal.hh"
#include "vteaccess-gtk4.h"

#define GDK_ARRAY_NAME char_positions
#define GDK_ARRAY_TYPE_NAME CharPositions
#define GDK_ARRAY_ELEMENT_TYPE int
#define GDK_ARRAY_BY_VALUE 1
#define GDK_ARRAY_PREALLOC 8
#define GDK_ARRAY_NO_MEMSET
#include "gdkarrayimpl.c"

typedef struct _VteAccessibleTextContents
{
        /* A GdkArrayImpl of attributes per byte */
        VteCharAttrList attrs;

        /* The byte position within the UTF-8 string where each visible
         * character starts.
         */
        CharPositions characters;

        /* The character position within the UTF-8 string where each line
         * break occurs. To get byte offset, use @characters.
         */
        CharPositions linebreaks;

        /* The UTF-8 string encoded as bytes so that we may reference it
         * using GBytes for "substrings". However @string does include a
         * trailing NUL byte in it's size so that the a11y infrastructure
         * may elide some string copies.
         */
        GBytes *string;

        /* Number of bytes in @string excluding trailing NUL. */
        gsize n_bytes;

        /* Number of unicode characters in @string. */
        gsize n_chars;

        /* The character position (not bytes) of the caret in @string */
        gsize caret;

        /* Cached column/row of the caret updated each time we are notified
         * of the caret having moved. We cache this so that we can elide
         * extraneous notifications after snapshoting. We will update the
         * carent position synchronously when notified so @caret may always
         * be relied upon as correct.
         */
        long cached_caret_column;
        long cached_caret_row;

#if GTK_CHECK_VERSION(4, 22, 0)
        /* The links in the text, sorted by their start character offset,
         * and non-overlapping.
         *
         * The hyperlinks (OSC 8) are collected when snapshotting; matches
         * of the match regexes are resolved lazily.
         */
        GPtrArray *links;
        guint links_resolved : 1;
#endif
} VteAccessibleTextContents;

#if GTK_CHECK_VERSION(4, 22, 0)

/* A link in the accessible text contents: either a hyperlink (OSC 8), or
 * a match of one of the match regexes.
 */
typedef struct _VteAccessibleLink
{
        /* The character position (not bytes) of the link start in @string */
        gsize start;

        /* The number of characters of the link */
        gsize n_chars;

        /* The link's target URI */
        char *uri;

        /* The accessible object for this link, created lazily */
        GtkAccessibleHyperlink *hyperlink;
} VteAccessibleLink;

static void
vte_accessible_link_free (VteAccessibleLink *link)
{
        g_clear_object (&link->hyperlink);
        g_free (link->uri);
        g_free (link);
}

static void
vte_accessible_text_contents_add_link (VteAccessibleTextContents *contents,
                                       gsize                      start,
                                       gsize                      n_chars,
                                       char                      *uri) /* takes ownership */
{
        auto link = g_new (VteAccessibleLink, 1);
        link->start = start;
        link->n_chars = n_chars;
        link->uri = uri;
        link->hyperlink = nullptr;

        g_ptr_array_add (contents->links, link);
}

#endif // gtk 4.22

typedef struct _VteAccessibleText
{
        VteTerminal               *terminal;
        VteAccessibleTextContents  contents[2];
        guint                      contents_flip : 1;
        guint                      text_scrolled : 1;
} VteAccessibleText;

static inline gboolean
_pango_color_equal(const PangoColor *a,
                   const PangoColor *b)
{
        return a->red   == b->red &&
               a->green == b->green &&
               a->blue  == b->blue;
}

static void
vte_accessible_text_contents_init (VteAccessibleTextContents *contents)
{
        vte_char_attr_list_init (&contents->attrs);
        char_positions_init (&contents->characters);
        char_positions_init (&contents->linebreaks);
        contents->string = nullptr;
        contents->n_bytes = 0;
        contents->n_chars = 0;
        contents->caret = 0;
        contents->cached_caret_row = 0;
        contents->cached_caret_column = 0;
#if GTK_CHECK_VERSION(4, 22, 0)
        contents->links = g_ptr_array_new_with_free_func ((GDestroyNotify)vte_accessible_link_free);
        contents->links_resolved = FALSE;
#endif
}

static void
vte_accessible_text_contents_clear (VteAccessibleTextContents *contents)
{
        vte_char_attr_list_clear (&contents->attrs);
        char_positions_clear (&contents->characters);
        char_positions_clear (&contents->linebreaks);
        g_clear_pointer (&contents->string, g_bytes_unref);
        contents->n_bytes = 0;
        contents->n_chars = 0;
        contents->caret = 0;
        contents->cached_caret_row = 0;
        contents->cached_caret_column = 0;
#if GTK_CHECK_VERSION(4, 22, 0)
        g_clear_pointer (&contents->links, g_ptr_array_unref);
#endif
}

static void
vte_accessible_text_contents_reset (VteAccessibleTextContents *contents)
{
        vte_char_attr_list_set_size (&contents->attrs, 0);
        char_positions_set_size (&contents->characters, 0);
        char_positions_set_size (&contents->linebreaks, 0);
        g_clear_pointer (&contents->string, g_bytes_unref);
        contents->n_bytes = 0;
        contents->n_chars = 0;
        contents->caret = 0;
        contents->cached_caret_row = 0;
        contents->cached_caret_column = 0;
#if GTK_CHECK_VERSION(4, 22, 0)
        while (contents->links->len > 0)
                g_ptr_array_remove_index (contents->links, contents->links->len - 1);
        contents->links_resolved = FALSE;
#endif
}

static const char *
vte_accessible_text_contents_get_string (VteAccessibleTextContents *contents,
                                         gsize                     *len)
{
        const char *ret;

        if (contents->string == nullptr || g_bytes_get_size (contents->string) == 0) {
                *len = 0;
                return "";
        }

        ret = (const char *)g_bytes_get_data (contents->string, len);

        if (*len > 0) {
                (*len)--;
        }

        return ret;
}

#if GTK_CHECK_VERSION(4, 15, 1)

static void
vte_accessible_text_contents_xy_from_offset (VteAccessibleTextContents *contents,
                                             int offset,
                                             int *x,
                                             int *y)
{
        int cur_offset = 0;
        int cur_x = -1;
        int cur_y = -1;
        int i;

        for (i = 0; i < int(char_positions_get_size (&contents->linebreaks)); i++) {
                int linebreak = *char_positions_index (&contents->linebreaks, i);

                if (offset < linebreak) {
                        cur_x = offset - cur_offset;
                        cur_y = i - 1;
                        break;
                }  else {
                        cur_offset = linebreak;
                }
        }

        if (i == int(char_positions_get_size (&contents->linebreaks))) {
                if (offset <= int(char_positions_get_size (&contents->characters))) {
                        cur_x = offset - cur_offset;
                        cur_y = i - 1;
                }
        }

        *x = cur_x;
        *y = cur_y;
}

#endif // gtk 4.16

static int
vte_accessible_text_contents_offset_from_xy (VteAccessibleTextContents *contents,
                                             int x,
                                             int y)
{
        int offset;
        int linebreak;
        int next_linebreak;

        if (y >= int(char_positions_get_size (&contents->linebreaks))) {
                y = int(char_positions_get_size (&contents->linebreaks)) - 1;
                if (y < 0) {
                        return 0;
                }
        }

        linebreak = *char_positions_index (&contents->linebreaks, y);
        if (y + 1 == int(char_positions_get_size (&contents->linebreaks))) {
                next_linebreak = int(char_positions_get_size (&contents->characters));
        } else {
                next_linebreak = *char_positions_index (&contents->linebreaks, y + 1);
        }

        offset = linebreak + x;
        if (offset >= next_linebreak) {
                offset = next_linebreak - 1;
        }

        return offset;
}

static gunichar
vte_accessible_text_contents_get_char_at (VteAccessibleTextContents *contents,
                                          guint                      offset)
{
        const char *str;

        if (contents->string == nullptr)
                return 0;

        if (offset >= contents->n_chars)
                return 0;

        g_assert (offset < char_positions_get_size (&contents->characters));

        str = (const char *)g_bytes_get_data (contents->string, nullptr);
        str += *char_positions_index (&contents->characters, offset);

        return g_utf8_get_char (str);

}

static GBytes *
_g_string_free_to_bytes_with_nul (GString *str)
{
        /* g_string_free_to_bytes() will have a trailing-NUL but not include it
         * in the size of the GBytes. We want the size included in our GBytes
         * so that GtkAccessibleText may avoid some copies.
         */
        gsize len = str->len + 1;
        return g_bytes_new_take (g_string_free (str, FALSE), len);
}

static inline gsize
vte_accessible_text_contents_find_caret (VteAccessibleTextContents *contents,
                                         long                       ccol,
                                         long                       crow)
{
        g_assert (contents != nullptr);

        /* Get the offsets to the beginnings of each line. */
        gsize caret = 0;
        for (gsize i = 0; i < char_positions_get_size (&contents->characters); i++) {
                /* Get the attributes for the current cell. */
                int offset = *char_positions_index (&contents->characters, i);
                const struct _VteCharAttributes *attrs = vte_char_attr_list_get (&contents->attrs, offset);

                /* If this cell is "before" the cursor, move the caret to be "here". */
                if ((attrs->row < crow) ||
                    ((attrs->row == crow) && (attrs->column < ccol))) {
                        caret = i + 1;
                }
        }

        return caret;
}

#if GTK_CHECK_VERSION(4, 22, 0)

/*
 * vte_accessible_text_contents_collect_hyperlinks:
 * @contents: the contents, freshly snapshot
 * @terminal: the terminal
 *
 * Collects the hyperlinks (OSC 8) of @contents into @contents->links.
 *
 * The visible rows have been thawed into the ring's writable region by
 * taking the text snapshot (get_text_displayed_a11y()), so that the
 * cells' hyperlink indices are real indices into the ring's hyperlink
 * pool here.
 *
 * Runs of characters sharing the same hyperlink index become one link.
 * Since the ring's pool shares an index among identical "id;uri" pairs,
 * index equality is the right run criterion. Runs may span soft-wrapped
 * rows; the newline characters inserted between rows end runs.
 */
static void
vte_accessible_text_contents_collect_hyperlinks (VteAccessibleTextContents *contents,
                                                 VteTerminal               *terminal)
{
        auto impl = _vte_terminal_get_impl (terminal);
        auto const bytes = (char const *)g_bytes_get_data (contents->string, nullptr);
        gsize n_chars = char_positions_get_size (&contents->characters);
        vte::base::Ring::hyperlink_idx_t cur_idx = 0;
        char *cur_uri = nullptr;
        gsize run_start = 0;

        g_assert (contents->links->len == 0);

        /* Without hyperlinks enabled there is nothing to collect. */
        if (!vte_terminal_get_allow_hyperlink (terminal))
                return;

        for (gsize i = 0; i < n_chars; i++) {
                int byte_offset = *char_positions_index (&contents->characters, i);
                const struct _VteCharAttributes *attr = vte_char_attr_list_get (&contents->attrs, byte_offset);
                char const *hyperlink = nullptr;
                vte::base::Ring::hyperlink_idx_t idx;

                /* The newlines inserted between rows are never part of a link. */
                if (bytes[byte_offset] == '\n') {
                        idx = 0;
                } else {
                        idx = impl->m_screen->row_data->get_hyperlink_at_position (attr->row, attr->column,
                                                                                   false, &hyperlink);
                        if (idx != 0) {
                                /* The URI is after the first ';' of the "id;uri" pair. */
                                auto separator = strchr (hyperlink != nullptr ? hyperlink : "", ';');
                                if (separator != nullptr)
                                        hyperlink = separator + 1;
                                else
                                        idx = 0; /* invalid; shouldn't happen */
                        } else {
                                hyperlink = nullptr;
                        }
                }

                if (idx != cur_idx) {
                        if (cur_idx != 0)
                                vte_accessible_text_contents_add_link (contents,
                                                                       run_start,
                                                                       i - run_start,
                                                                       cur_uri);
                        run_start = i;
                        cur_idx = idx;
                        cur_uri = g_strdup (hyperlink);
                }
        }

        if (cur_idx != 0)
                vte_accessible_text_contents_add_link (contents,
                                                       run_start,
                                                       n_chars - run_start,
                                                       cur_uri);

        _vte_debug_print (vte::debug::category::ALLY,
                          "Collected {} hyperlinks",
                          contents->links->len);
}

#endif // gtk 4.22

static void
vte_accessible_text_contents_snapshot (VteAccessibleTextContents *contents,
                                       VteTerminal               *terminal)
{
        auto impl = _vte_terminal_get_impl (terminal);
        GString *gstr = g_string_new (nullptr);

        try {
                impl->get_text_displayed_a11y (gstr, &contents->attrs);
        } catch (...) {
                g_string_truncate (gstr, 0);
        }

        if (vte_char_attr_list_get_size (&contents->attrs) >= G_MAXINT) {
                g_string_truncate (gstr, 0);
                return;
        }

        /* Get the offsets to the beginnings of each character. */
        int i = 0;
        const char *next = gstr->str;
        int n_attrs = int(vte_char_attr_list_get_size (&contents->attrs));
        while (i < n_attrs) {
                char_positions_append (&contents->characters, &i);
                next = g_utf8_next_char (next);
                if (next != nullptr) {
                        i = next - gstr->str;
                        continue;
                }
                break;
        }

        /* Find offsets for the beginning of lines. */
        gsize n_chars = char_positions_get_size (&contents->characters);
        int row;
        for (i = 0, row = 0; i < int(n_chars); i++) {
                /* Get the attributes for the current cell. */
                int offset = *char_positions_index (&contents->characters, i);
                const struct _VteCharAttributes *attrs = vte_char_attr_list_get (&contents->attrs, offset);

                /* If this character is on a row different from the row
                 * the character we looked at previously was on, then
                 * it's a new line and we need to keep track of where
                 * it is. */
                if ((i == 0) || (attrs->row != row)) {
                        _vte_debug_print (vte::debug::category::ALLY,
                                          "Row {}/{} begins at {}",
                                          int(char_positions_get_size(&contents->linebreaks)),
                                          attrs->row, i);
                        char_positions_append (&contents->linebreaks, &i);
                }

                row = attrs->row;
        }

        /* Add the final line break. */
        char_positions_append (&contents->linebreaks, &i);

        /* Update the caret position. */
        long ccol, crow;
        vte_terminal_get_cursor_position (terminal, &ccol, &crow);
        _vte_debug_print (vte::debug::category::ALLY,
                          "Cursor at ({}, {})",
                          ccol, crow);
        gsize caret = vte_accessible_text_contents_find_caret (contents, ccol, crow);

        contents->n_bytes = gstr->len;
        contents->n_chars = n_chars;
        contents->string = _g_string_free_to_bytes_with_nul (gstr);
        contents->caret = caret;
        contents->cached_caret_column = ccol;
        contents->cached_caret_row = crow;

#if GTK_CHECK_VERSION(4, 22, 0)
        vte_accessible_text_contents_collect_hyperlinks (contents, terminal);
#endif

        _vte_debug_print (vte::debug::category::ALLY,
                          "Refreshed accessibility snapshot, "
                          "{} cells, {} characters",
                          long(vte_char_attr_list_get_size(&contents->attrs)),
                          long(char_positions_get_size (&contents->characters)));
}

static GBytes *
vte_accessible_text_contents_slice (VteAccessibleTextContents *contents,
                                    guint                      start,
                                    guint                      end)
{
        static const char empty[] = {0};
        guint start_offset;
        guint end_offset;

        g_assert (contents != nullptr);

        if (contents->string == nullptr)
                return g_bytes_new_static (empty, sizeof empty);

        if (start > contents->n_chars)
                start = contents->n_chars;

        if (end > contents->n_chars)
                end = contents->n_chars;

        if (end < start)
                std::swap (end, start);

        g_assert (start <= char_positions_get_size (&contents->characters));
        g_assert (end <= char_positions_get_size (&contents->characters));

        if (start == char_positions_get_size (&contents->characters))
                start_offset = g_bytes_get_size (contents->string);
        else
                start_offset = *char_positions_index (&contents->characters, start);

        if (end == char_positions_get_size (&contents->characters))
                end_offset = g_bytes_get_size (contents->string);
        else
                end_offset = *char_positions_index (&contents->characters, end);

        g_assert (start_offset <= end_offset);

        if (start_offset == end_offset)
                return g_bytes_new_static (empty, sizeof empty);

        return g_bytes_new_from_bytes (contents->string, start_offset, end_offset - start_offset);
}

static void
vte_accessible_text_free (VteAccessibleText *state)
{
        vte_accessible_text_contents_clear (&state->contents[0]);
        vte_accessible_text_contents_clear (&state->contents[1]);
        state->terminal = nullptr;
        g_free (state);
}

static VteAccessibleText *
vte_accessible_text_get (VteTerminal *terminal)
{
        return (VteAccessibleText *)g_object_get_data (G_OBJECT (terminal), "VTE_ACCESSIBLE_TEXT");
}

static GBytes *
vte_accessible_text_get_contents (GtkAccessibleText *accessible,
                                  guint              start,
                                  guint              end)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);
        VteAccessibleTextContents *contents = nullptr;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        contents = &state->contents[state->contents_flip];

        return vte_accessible_text_contents_slice (contents, start, end);
}

static GBytes *
vte_accessible_text_get_contents_at (GtkAccessibleText            *accessible,
                                     guint                         offset,
                                     GtkAccessibleTextGranularity  granularity,
                                     guint                        *start,
                                     guint                        *end)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);
        VteAccessibleTextContents *contents;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        auto impl = _vte_terminal_get_impl (terminal);

        contents = &state->contents[state->contents_flip];

        if (contents->string == nullptr) {
                *start = 0;
                *end = 0;
                return nullptr;
        }

        if (offset > contents->n_chars) {
                offset = contents->n_chars;
        }

        switch (granularity) {
        case GTK_ACCESSIBLE_TEXT_GRANULARITY_CHARACTER: {
                *start = offset;
                *end = offset + 1;
                return vte_accessible_text_contents_slice (contents, offset, offset + 1);
        }

        case GTK_ACCESSIBLE_TEXT_GRANULARITY_LINE: {
                guint char_offset = *char_positions_index (&contents->characters, offset);
                guint line;

                for (line = 0;
                     line < char_positions_get_size (&contents->linebreaks);
                     line++) {
                        guint line_offset = *char_positions_index (&contents->linebreaks, line);

                        if (line_offset > offset) {
                                line--;
                                break;
                        }
                }

                _vte_debug_print (vte::debug::category::ALLY,
                                  "Character {} is on line {}",
                                  offset, line);

                *start = *char_positions_index (&contents->linebreaks, line);
                if (line + 1 < char_positions_get_size (&contents->linebreaks))
                        *end = *char_positions_index (&contents->linebreaks, line + 1);
                else
                        *end = contents->n_chars;

                return vte_accessible_text_contents_slice (contents, *start, *end);
        }

        case GTK_ACCESSIBLE_TEXT_GRANULARITY_WORD: {
                gunichar ch = vte_accessible_text_contents_get_char_at (contents, offset);

                if (ch == 0)
                        break;
                if (!impl->is_word_char (ch)) {
                        /* Find the end of the previous word, updating the offset to this positio n*/
                        while (offset >= 0 &&
                               (ch = vte_accessible_text_contents_get_char_at (contents, offset)) &&
                               !impl->is_word_char (ch)) {
                                offset--;
                        }
                }
                *start = offset;
                *end = offset;

                while (*start >= 0 &&
                       (ch = vte_accessible_text_contents_get_char_at (contents, *start)) &&
                       impl->is_word_char (ch)) {
                        (*start)--;
                }
                /* Now, *start points one char before the real word start offset, so adjust it */
                (*start)++;

                while (*end < contents->n_chars &&
                       (ch = vte_accessible_text_contents_get_char_at (contents, *end)) &&
                       impl->is_word_char (ch)) {
                        (*end)++;
                }

                return vte_accessible_text_contents_slice (contents, *start, *end);
        }

        case GTK_ACCESSIBLE_TEXT_GRANULARITY_SENTENCE:
        case GTK_ACCESSIBLE_TEXT_GRANULARITY_PARAGRAPH:
        default:
                break;
        }

        *start = 0;
        *end = 0;
        return nullptr;
}

static guint
vte_accessible_text_get_caret_position (GtkAccessibleText *accessible)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);

        g_assert (VTE_IS_TERMINAL (accessible));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        return state->contents[state->contents_flip].caret;
}

static gboolean
vte_accessible_text_get_selection (GtkAccessibleText       *accessible,
                                   gsize                   *n_ranges,
                                   GtkAccessibleTextRange **ranges)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);

        g_assert (VTE_IS_TERMINAL (terminal));

        if (n_ranges) [[likely]]
                *n_ranges = 0;
        if (ranges)
                *ranges = nullptr;

        try {
                auto impl = _vte_terminal_get_impl (terminal);
                VteAccessibleTextContents *contents = &state->contents[state->contents_flip];
                GtkAccessibleTextRange range;

                if (impl->m_selection_resolved.empty() ||
                    impl->m_selection[std::to_underlying(vte::platform::ClipboardType::PRIMARY)] == nullptr)
                        return FALSE;

                if (n_ranges) [[likely]]
                        *n_ranges = 1;
                if (!ranges)
                        return true;

                auto start_column = impl->m_selection_resolved.start_column();
                auto start_row = impl->m_selection_resolved.start_row();
                auto end_column = impl->m_selection_resolved.end_column();
                auto end_row = impl->m_selection_resolved.end_row();

                auto start_offset = vte_accessible_text_contents_offset_from_xy (contents, start_column, start_row);
                auto end_offset = vte_accessible_text_contents_offset_from_xy (contents, end_column, end_row);

                range.start = gsize(start_offset);
                range.length = gsize(end_offset - start_offset);

                *ranges = (GtkAccessibleTextRange *)g_memdup2 (&range, sizeof range);

                return TRUE;
        } catch (...) { }

        return FALSE;
}

static gboolean
vte_accessible_text_get_attributes (GtkAccessibleText        *accessible,
                                    guint                     offset,
                                    gsize                    *n_ranges,
                                    GtkAccessibleTextRange  **ranges,
                                    char                   ***attribute_names,
                                    char                   ***attribute_values)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);
        VteAccessibleTextContents *contents;
        struct _VteCharAttributes cur_attr;
        struct _VteCharAttributes attr;
        GtkAccessibleTextRange range;
        struct {
                const char *name;
                const char *value;
        } attrs[4];
        char fg_color[16];
        char bg_color[16];
        guint n_attrs = 0;
        guint start = 0;
        guint end = 0;
        guint i;

        g_assert (VTE_IS_TERMINAL (accessible));

        contents = &state->contents[state->contents_flip];

        if (n_ranges) [[likely]]
                *n_ranges = 0;
        if (ranges)
                *ranges = nullptr;
        if (attribute_names)
                *attribute_names = nullptr;
        if (attribute_values)
                *attribute_values = nullptr;

        attr = *vte_char_attr_list_get (&contents->attrs, offset);
        start = 0;
        for (i = offset; i--;) {
                cur_attr = *vte_char_attr_list_get (&contents->attrs, i);
                if (!_pango_color_equal (&cur_attr.fore, &attr.fore) ||
                    !_pango_color_equal (&cur_attr.back, &attr.back) ||
                    cur_attr.underline != attr.underline ||
                    cur_attr.strikethrough != attr.strikethrough) {
                        start = i + 1;
                        break;
                }
        }
        end = vte_char_attr_list_get_size (&contents->attrs) - 1;
        for (i = offset + 1; i < vte_char_attr_list_get_size (&contents->attrs); i++) {
                cur_attr = *vte_char_attr_list_get (&contents->attrs, i);
                if (!_pango_color_equal (&cur_attr.fore, &attr.fore) ||
                    !_pango_color_equal (&cur_attr.back, &attr.back) ||
                    cur_attr.underline != attr.underline ||
                    cur_attr.strikethrough != attr.strikethrough) {
                        end = i - 1;
                        break;
                }
        }

        range.start = start;
        range.length = end - start;

        if (range.length == 0)
                return FALSE;

        if (attr.underline) {
                attrs[n_attrs].name = "underline";
                attrs[n_attrs].value = "true";
                n_attrs++;
        }

        if (attr.strikethrough) {
                attrs[n_attrs].name = "strikethrough";
                attrs[n_attrs].value = "true";
                n_attrs++;
        }

        g_snprintf (fg_color, sizeof fg_color, "%u,%u,%u",
                    attr.fore.red, attr.fore.green, attr.fore.blue);
        attrs[n_attrs].name = "fg-color";
        attrs[n_attrs].value = fg_color;
        n_attrs++;

        g_snprintf (bg_color, sizeof bg_color, "%u,%u,%u",
                    attr.back.red, attr.back.green, attr.back.blue);
        attrs[n_attrs].name = "bg-color";
        attrs[n_attrs].value = bg_color;
        n_attrs++;

        if (attribute_names) {
                *attribute_names = g_new0 (char *, n_attrs + 1);
                for (i = 0; i < n_attrs; i++)
                        (*attribute_names)[i] = g_strdup (attrs[i].name);
        }
        if (attribute_values) {
                *attribute_values = g_new0 (char *, n_attrs + 1);
                for (i = 0; i < n_attrs; i++)
                        (*attribute_values)[i] = g_strdup (attrs[i].value);
        }
        if (n_ranges) [[likely]]
                *n_ranges = n_attrs;
        if (ranges) {
                *ranges = g_new (GtkAccessibleTextRange, n_attrs);
                for (i = 0; i < n_attrs; i++)
                        *(*ranges + i) = range;
        }

        return TRUE;
}

#if GTK_CHECK_VERSION(4, 15, 1)

static gboolean
vte_accessible_text_get_extents (GtkAccessibleText *accessible,
                                 unsigned int       start,
                                 unsigned int       end,
                                 graphene_rect_t   *extents)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        graphene_rect_t start_rect;
        graphene_rect_t end_rect;
        int start_x, start_y;
        int end_x, end_y;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (extents != nullptr);

        auto impl = _vte_terminal_get_impl (terminal);
        auto state = vte_accessible_text_get (terminal);
        auto contents = &state->contents[state->contents_flip];

        glong cell_width = vte_terminal_get_char_width (terminal);
        glong cell_height = vte_terminal_get_char_height (terminal);
        glong columns = vte_terminal_get_column_count (terminal);

        vte_accessible_text_contents_xy_from_offset (contents, start, &start_x, &start_y);
        vte_accessible_text_contents_xy_from_offset (contents, end, &end_x, &end_y);

        start_rect.origin.x = start_x * cell_width;
        start_rect.origin.y = start_y * cell_height;
        start_rect.size.width = cell_width;
        start_rect.size.height = cell_height;

        end_rect.origin.x = end_x * cell_width;
        end_rect.origin.y = end_y * cell_height;
        end_rect.size.width = cell_width;
        end_rect.size.height = cell_height;

        graphene_rect_union (&start_rect, &end_rect, extents);

        /* If the Y position of the two lines do not match, then we need
         * to extend the area to contain all possible wrap-around text
         * for the region.
         *
         * This does not attempt to try to find the earliest/latest character
         * on each line which could be an opportunity for shrinking the
         * included extents.
         */
        if (!_vte_double_equal (end_rect.origin.y, start_rect.origin.y)) {
                extents->origin.x = 0;
                extents->size.width = cell_width * columns;
        }

        extents->origin.x += impl->m_border.left;
        extents->origin.y += impl->m_border.top;

        return TRUE;
}

static gboolean
vte_accessible_text_get_offset (GtkAccessibleText      *accessible,
                                const graphene_point_t *point,
                                unsigned int           *offset)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);

        g_assert (VTE_IS_TERMINAL (terminal));

        auto impl = _vte_terminal_get_impl (terminal);
        auto state = vte_accessible_text_get (terminal);
        auto contents = &state->contents[state->contents_flip];

        glong cell_width = vte_terminal_get_char_width (terminal);
        glong cell_height = vte_terminal_get_char_height (terminal);

        int x = (point->x - impl->m_border.left) / cell_width;
        int y = (point->y - impl->m_border.top) / cell_height;

        *offset = vte_accessible_text_contents_offset_from_xy (contents, x, y);

        return TRUE;
}

#endif // gtk 4.16

void
_vte_accessible_text_iface_init (GtkAccessibleTextInterface *iface)
{
        iface->get_attributes = vte_accessible_text_get_attributes;
        iface->get_caret_position = vte_accessible_text_get_caret_position;
        iface->get_contents = vte_accessible_text_get_contents;
        iface->get_contents_at = vte_accessible_text_get_contents_at;
        iface->get_selection = vte_accessible_text_get_selection;

#if GTK_CHECK_VERSION(4, 15, 1)
        iface->get_offset = vte_accessible_text_get_offset;
        iface->get_extents = vte_accessible_text_get_extents;
#endif
}

#if GTK_CHECK_VERSION(4, 22, 0)

/*
 * vte_accessible_text_contents_char_from_offset:
 * @contents: the contents
 * @byte_offset: a byte offset into @string
 *
 * Returns the number of characters starting before @byte_offset.
 */
static gsize
vte_accessible_text_contents_char_from_offset (VteAccessibleTextContents *contents,
                                               gsize                      byte_offset)
{
        gsize lo = 0;
        gsize hi = char_positions_get_size (&contents->characters);

        while (lo < hi) {
                gsize mid = lo + (hi - lo) / 2;
                if (gsize(*char_positions_index (&contents->characters, mid)) < byte_offset)
                        lo = mid + 1;
                else
                        hi = mid;
        }

        return lo;
}

/*
 * vte_accessible_text_contents_ensure_links:
 * @contents: the contents
 * @terminal: the terminal
 *
 * Resolves the matches of the terminal's match regexes into links,
 * in addition to the hyperlinks (OSC 8) collected when snapshotting.
 *
 * This is done lazily, at most once per snapshot, since enumerating
 * the matches is more expensive than collecting the hyperlinks.
 *
 * Matches overlapping a hyperlink are skipped; explicit hyperlinks
 * take precedence over matches.
 */
static void
vte_accessible_text_contents_ensure_links (VteAccessibleTextContents *contents,
                                           VteTerminal               *terminal)
{
        auto impl = _vte_terminal_get_impl (terminal);
        std::vector<vte::terminal::Terminal::RegexMatch> matches;
        char const *str;
        gsize len;

        if (contents->links_resolved)
                return;

        contents->links_resolved = TRUE;

        if (impl->m_match_regexes.empty())
                return;

        str = vte_accessible_text_contents_get_string (contents, &len);

        try {
                impl->regex_match_enumerate (str, len, matches);
        } catch (...) {
                return;
        }

        for (auto const& m : matches) {
                gsize start = vte_accessible_text_contents_char_from_offset (contents, m.start);
                gsize end = vte_accessible_text_contents_char_from_offset (contents, m.end);

                if (end <= start)
                        continue;

                /* Skip matches overlapping a link; the hyperlinks collected
                 * when snapshotting take precedence, and the enumerator
                 * already skipped overlapping matches.
                 */
                bool overlaps = false;
                for (guint i = 0; i < contents->links->len; i++) {
                        auto link = (VteAccessibleLink *)g_ptr_array_index (contents->links, i);
                        if (start < link->start + link->n_chars && link->start < end) {
                                overlaps = true;
                                break;
                        }
                }

                if (!overlaps)
                        vte_accessible_text_contents_add_link (contents,
                                                               start,
                                                               end - start,
                                                               g_strndup (str + m.start, m.end - m.start));
        }

        /* Keep the links sorted by their start offset. Note that
         * g_ptr_array_sort() passes pointers to the elements.
         */
        g_ptr_array_sort (contents->links, [](gconstpointer a, gconstpointer b) {
                auto const* link_a = *(VteAccessibleLink const **)a;
                auto const* link_b = *(VteAccessibleLink const **)b;
                if (link_a->start < link_b->start)
                        return -1;
                if (link_a->start > link_b->start)
                        return 1;
                return 0;
        });

        _vte_debug_print (vte::debug::category::ALLY,
                          "Resolved {} links",
                          contents->links->len);
}

static VteAccessibleTextContents *
vte_accessible_hypertext_get_contents (GtkAccessibleHypertext *hypertext)
{
        VteTerminal *terminal = VTE_TERMINAL (hypertext);
        VteAccessibleText *state = vte_accessible_text_get (terminal);

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        return &state->contents[state->contents_flip];
}

static guint
vte_accessible_hypertext_get_n_links (GtkAccessibleHypertext *hypertext)
{
        auto contents = vte_accessible_hypertext_get_contents (hypertext);

        vte_accessible_text_contents_ensure_links (contents, VTE_TERMINAL (hypertext));

        return contents->links->len;
}

static GtkAccessibleHyperlink *
vte_accessible_hypertext_get_link (GtkAccessibleHypertext *hypertext,
                                   guint                   index)
{
        auto contents = vte_accessible_hypertext_get_contents (hypertext);

        vte_accessible_text_contents_ensure_links (contents, VTE_TERMINAL (hypertext));

        if (index >= contents->links->len)
                return nullptr;

        auto link = (VteAccessibleLink *)g_ptr_array_index (contents->links, index);

        if (link->hyperlink == nullptr) {
                GtkAccessibleTextRange bounds;
                bounds.start = link->start;
                bounds.length = link->n_chars;

                link->hyperlink = gtk_accessible_hyperlink_new (hypertext, index, link->uri, &bounds);

                /* Links in the terminal are not focusable. */
                gtk_accessible_hyperlink_set_platform_state (link->hyperlink,
                                                             GTK_ACCESSIBLE_PLATFORM_STATE_FOCUSABLE,
                                                             FALSE);
        }

        return link->hyperlink;
}

static guint
vte_accessible_hypertext_get_link_at (GtkAccessibleHypertext *hypertext,
                                      guint                   offset)
{
        auto contents = vte_accessible_hypertext_get_contents (hypertext);

        vte_accessible_text_contents_ensure_links (contents, VTE_TERMINAL (hypertext));

        /* The links are sorted by start offset and non-overlapping. */
        for (guint i = 0; i < contents->links->len; i++) {
                auto link = (VteAccessibleLink *)g_ptr_array_index (contents->links, i);

                if (offset < link->start)
                        break;
                if (offset < link->start + link->n_chars)
                        return i;
        }

        return G_MAXUINT;
}

void
_vte_accessible_hypertext_iface_init (GtkAccessibleHypertextInterface *iface)
{
        iface->get_n_links = vte_accessible_hypertext_get_n_links;
        iface->get_link = vte_accessible_hypertext_get_link;
        iface->get_link_at = vte_accessible_hypertext_get_link_at;
}

#endif // gtk 4.22

static void
vte_accessible_text_contents_changed (VteTerminal       *terminal,
                                      VteAccessibleText *state)
{
        VteAccessibleTextContents *next = nullptr;
        VteAccessibleTextContents *prev = nullptr;
        const char *nextstr;
        const char *prevstr;
        gsize prevlen;
        gsize nextlen;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        if (!vte_terminal_get_enable_a11y (terminal))
          return;

        if (state->text_scrolled) {
                state->text_scrolled = FALSE;
                return;
        }

        prev = &state->contents[state->contents_flip];
        next = &state->contents[!state->contents_flip];

        /* Get a new snapshot of contents so that we can compare this to the
         * previous contents. That way we can discover if it was a backspace
         * that occurred or if it's more than that.
         *
         * We do not filp state->contents_flip immediately so that we can
         * allow the AT context the ability to access the current contents
         * on DELETE operations.
         */
        vte_accessible_text_contents_reset (next);
        vte_accessible_text_contents_snapshot (next, state->terminal);

        nextstr = vte_accessible_text_contents_get_string (next, &nextlen);
        prevstr = vte_accessible_text_contents_get_string (prev, &prevlen);

        vte_assert_cmpint (char_positions_get_size (&prev->characters), ==, prev->n_chars);
        vte_assert_cmpint (char_positions_get_size (&next->characters), ==, next->n_chars);

        /* NOTE:
         *
         * The code below is based upon what vteaccess.cc did for GTK 3.
         *
         * It just looks for a long prefix match, and then a long suffix
         * match and attempts to diff what is between those to end points.
         *
         * Scrolling based changes are handled separately.
         */

        const char *prevc = prevstr;
        const char *nextc = nextstr;
        gsize offset = 0;

        /* Find the beginning of changes */
        while ((offset < prev->n_chars) && (offset < next->n_chars)) {
                gunichar prevch = g_utf8_get_char (prevc);
                gunichar nextch = g_utf8_get_char (nextc);

                if (prevch != nextch) {
                        break;
                }

                offset++;

                prevc = g_utf8_next_char (prevc);
                nextc = g_utf8_next_char (nextc);
        }

        /* Find the end of changes */
        gsize next_end = next->n_chars;
        gsize prev_end = prev->n_chars;

        prevc = prevstr + prevlen;
        nextc = nextstr + nextlen;

        while ((next_end > offset) && (prev_end > offset)) {
                prevc = g_utf8_prev_char (prevc);
                nextc = g_utf8_prev_char (nextc);

                gunichar prevch = g_utf8_get_char (prevc);
                gunichar nextch = g_utf8_get_char (nextc);

                if (prevch != nextch) {
                        break;
                }

                next_end--;
                prev_end--;
        }

        if (offset < prev_end) {
                gtk_accessible_text_update_contents (GTK_ACCESSIBLE_TEXT (terminal),
                                                     GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_REMOVE,
                                                     offset, prev_end);
        }

        state->contents_flip = !state->contents_flip;

        if (offset < next_end) {
                gtk_accessible_text_update_contents (GTK_ACCESSIBLE_TEXT (terminal),
                                                     GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_INSERT,
                                                     offset, next_end);
        }

        if (prev->caret != next->caret) {
                gtk_accessible_text_update_caret_position (GTK_ACCESSIBLE_TEXT (terminal));
        }
}

static void
vte_accessible_text_cursor_moved (VteTerminal       *terminal,
                                  VteAccessibleText *state)
{
        VteAccessibleTextContents *contents = nullptr;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        if (!vte_terminal_get_enable_a11y (terminal))
          return;

        contents = &state->contents[state->contents_flip];

        long ccol, crow;
        vte_terminal_get_cursor_position (terminal, &ccol, &crow);
        if (ccol == contents->cached_caret_column && crow == contents->cached_caret_row) {
                return;
        }

        _vte_debug_print (vte::debug::category::ALLY,
                          "Cursor at ({}, {})",
                          ccol, crow);

        contents->cached_caret_column = ccol;
        contents->cached_caret_row = crow;
        contents->caret = vte_accessible_text_contents_find_caret (contents, ccol, crow);

        gtk_accessible_text_update_caret_position (GTK_ACCESSIBLE_TEXT (terminal));
}

static void
vte_accessible_text_window_title_changed (VteTerminal       *terminal,
                                          VteAccessibleText *state)
{
        const char *window_title;

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        if (!vte_terminal_get_enable_a11y (terminal))
          return;

        window_title = vte_terminal_get_window_title (terminal);

        gtk_accessible_update_property (GTK_ACCESSIBLE (terminal),
                                        GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, window_title ? window_title : "",
                                        GTK_ACCESSIBLE_VALUE_UNDEFINED);
}

static void
vte_accessible_text_selection_changed (VteTerminal       *terminal,
                                       VteAccessibleText *state)
{
        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        if (!vte_terminal_get_enable_a11y (terminal))
          return;

        gtk_accessible_text_update_caret_position (GTK_ACCESSIBLE_TEXT (terminal));
        gtk_accessible_text_update_selection_bound (GTK_ACCESSIBLE_TEXT (terminal));
}

void
_vte_accessible_text_init (GtkAccessibleText *accessible)
{
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state;

        state = g_new0 (VteAccessibleText, 1);
        state->terminal = terminal;

        vte_accessible_text_contents_init (&state->contents[0]);
        vte_accessible_text_contents_init (&state->contents[1]);

        g_object_set_data_full (G_OBJECT (terminal),
                                "VTE_ACCESSIBLE_TEXT",
                                state,
                                (GDestroyNotify)vte_accessible_text_free);

        g_signal_connect (terminal,
                          "contents-changed",
                          G_CALLBACK (vte_accessible_text_contents_changed),
                          state);
        g_signal_connect (terminal,
                          "cursor-moved",
                          G_CALLBACK (vte_accessible_text_cursor_moved),
                          state);
        g_signal_connect (terminal,
                          "selection-changed",
                          G_CALLBACK (vte_accessible_text_selection_changed),
                          state);
        g_signal_connect (terminal,
                          "window-title-changed",
                          G_CALLBACK (vte_accessible_text_window_title_changed),
                          state);

        const char *window_title = vte_terminal_get_window_title (terminal);

        gtk_accessible_update_property (GTK_ACCESSIBLE (accessible),
                                        GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, window_title ? window_title : "",
                                        GTK_ACCESSIBLE_PROPERTY_HAS_POPUP, TRUE,
                                        GTK_ACCESSIBLE_PROPERTY_LABEL, "Terminal",
                                        GTK_ACCESSIBLE_PROPERTY_MULTI_LINE, TRUE,
                                        GTK_ACCESSIBLE_VALUE_UNDEFINED);
}

static void
get_offset_for_lines (VteAccessibleTextContents *contents,
                      gsize                      line_start,
                      gsize                      line_count,
                      gsize                     *start_offset,
                      gsize                     *end_offset)
{
        gsize n_linebreaks = char_positions_get_size (&contents->linebreaks);

        if (line_start >= n_linebreaks) {
                *start_offset = contents->n_chars;
                *end_offset = contents->n_chars;
                return;
        }

        *start_offset = *char_positions_index (&contents->linebreaks, line_start);

        if (line_start + line_count >= n_linebreaks) {
                *end_offset = contents->n_chars;
        } else {
                *end_offset = *char_positions_index (&contents->linebreaks, line_start + line_count);
        }
}

void
_vte_accessible_text_scrolled (GtkAccessibleText *accessible, long delta)
{
        gsize start_offset, end_offset;
        gsize nextlen, prevlen;
        const char *nextstr, *prevstr;
        VteTerminal *terminal = VTE_TERMINAL (accessible);
        VteAccessibleText *state = vte_accessible_text_get (terminal);
        VteAccessibleTextContents *prev = &state->contents[state->contents_flip];
        VteAccessibleTextContents *next = &state->contents[!state->contents_flip];

        g_assert (VTE_IS_TERMINAL (terminal));
        g_assert (state != nullptr);
        g_assert (state->terminal == terminal);

        if (!vte_terminal_get_enable_a11y (terminal))
                return;

        _vte_debug_print (vte::debug::category::ALLY,
                          "Text scrolled by {} lines", delta);

        vte_accessible_text_contents_reset (next);
        vte_accessible_text_contents_snapshot (next, state->terminal);

        if (delta > 0) {
                /* Scrolling down: lines at the top disappeared, new lines appeared at bottom */
                gsize n_linebreaks = char_positions_get_size (&prev->linebreaks);
                gsize n_lines = n_linebreaks > 0 ? n_linebreaks - 1 : 0;
                gsize lines_to_remove = MIN((gsize)delta, n_lines);
                get_offset_for_lines (prev, 0, lines_to_remove, &start_offset, &end_offset);
                if (end_offset > 0) {
                        /* Notify that text was removed from the beginning */
                        gtk_accessible_text_update_contents (accessible,
                                                             GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_REMOVE,
                                                             start_offset, end_offset);
                                
                        /* Notify that new text was added at the end */
                        state->contents_flip = !state->contents_flip;
                        nextstr = vte_accessible_text_contents_get_string (next, &nextlen);
                        prevstr = vte_accessible_text_contents_get_string (prev, &prevlen);
                        gsize after_scroll_offset = *char_positions_index(&prev->linebreaks, lines_to_remove);
                        gsize byte_offset = after_scroll_offset < prev->n_chars
                                ? *char_positions_index (&prev->characters, after_scroll_offset)
                                : prev->n_bytes;
                        const char *prevc = prevstr + byte_offset;
                        const char *nextc = nextstr;
                        gsize diff_start_offset = 0;
                        gsize prev_chars_remaining = prev->n_chars - after_scroll_offset;

                        /* Find the beginning of changes */
                        while ((diff_start_offset < prev_chars_remaining) &&
                               (diff_start_offset < next->n_chars)) {
                                gunichar prevch = g_utf8_get_char (prevc);
                                gunichar nextch = g_utf8_get_char (nextc);

                                if (prevch != nextch) {
                                        break;
                                }

                                diff_start_offset++;

                                prevc = g_utf8_next_char (prevc);
                                nextc = g_utf8_next_char (nextc);
                        }

                        gtk_accessible_text_update_contents (accessible,
                                                             GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_INSERT,
                                                             diff_start_offset,
                                                             next->n_chars);
                }
        } else if (delta < 0) {
                /* Scrolling up: lines at the bottom disappeared, new lines appeared at top */
                gsize n_linebreaks = char_positions_get_size (&prev->linebreaks);
                gsize n_lines = n_linebreaks > 0 ? n_linebreaks - 1 : 0;
                gsize lines_to_remove = MIN((gsize)-delta, n_lines);
                if (lines_to_remove > 0 && char_positions_get_size(&prev->linebreaks) > 0) {
                        /* Find how many characters were in the removed lines from bottom */
                        gsize start_remove = char_positions_get_size(&prev->linebreaks) - lines_to_remove - 1;
                        gsize chars_removed = 0;
                        if (start_remove < char_positions_get_size(&prev->linebreaks)) {
                                gsize remove_start_pos = *char_positions_index(&prev->linebreaks, start_remove);
                                chars_removed = prev->n_chars - remove_start_pos;
                        } else {
                                chars_removed = prev->n_chars;
                        }

                        if (chars_removed > 0) {
                                /* Notify that text was removed from the end */
                                gtk_accessible_text_update_contents(accessible,
                                                                    GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_REMOVE,
                                                                    prev->n_chars - chars_removed, prev->n_chars);
                                
                                /* Notify that new text was added at the beginning */
                                gsize unchanged_start = *char_positions_index(&next->linebreaks, lines_to_remove);
                                state->contents_flip = !state->contents_flip;
                                gtk_accessible_text_update_contents(accessible,
                                                                    GTK_ACCESSIBLE_TEXT_CONTENT_CHANGE_INSERT,
                                                                    0, unchanged_start);
                        }
                }
        }

        state->text_scrolled = TRUE;
        if (prev->caret != next->caret) {
                gtk_accessible_text_update_caret_position (GTK_ACCESSIBLE_TEXT (terminal));
        }
}
