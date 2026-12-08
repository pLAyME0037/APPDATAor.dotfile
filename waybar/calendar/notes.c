#include "notes.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CAL_MAX_FILE_BYTES (8 * 1024 * 1024)

static void set_err(char **out_err, const char *msg) {
    if (out_err && !*out_err) {
        *out_err = g_strdup(msg);
    }
}

static void cal_note_clear(gpointer ptr) {
    CalNote *n = (CalNote *)ptr;
    if (!n) {
        return;
    }
    g_free(n->text);
    n->text = NULL;
}

static void cal_holiday_clear(gpointer ptr) {
    CalHoliday *h = (CalHoliday *)ptr;
    if (!h) {
        return;
    }
    g_free(h->name);
    h->name = NULL;
}

bool cal_is_leap_year(int year) {
    if ((year % 400) == 0) {
        return true;
    }
    if ((year % 100) == 0) {
        return false;
    }
    return (year % 4) == 0;
}

int cal_iso_weekday(int year, int month, int day) {
    return (cal_day_of_week(year, month, day) + 6) % 7;
}

int cal_iso_week_number(int year, int month, int day) {
    if (year < 1 || month < 1 || month > 12) {
        return 0;
    }
    int md = cal_days_in_month(year, month);
    if (day < 1 || day > md) {
        return 0;
    }

    int yday = day;
    for (int m = 1; m < month; m++) {
        yday += cal_days_in_month(year, m);
    }

    int wday_iso = cal_iso_weekday(year, month, day) + 1;
    int thu_yday = yday + (4 - wday_iso);

    if (thu_yday < 1) {
        int prev_year_days = 365;
        if (cal_is_leap_year(year - 1)) {
            prev_year_days = 366;
        }
        return 1 + (prev_year_days + thu_yday - 1) / 7;
    }

    int cur_year_days = 365;
    if (cal_is_leap_year(year)) {
        cur_year_days = 366;
    }
    if (thu_yday > cur_year_days) {
        return 1;
    }
    return 1 + (thu_yday - 1) / 7;
}

int cal_days_in_month(int year, int month) {
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    if (month == 2 && cal_is_leap_year(year)) {
        return 29;
    }
    return mdays[month - 1];
}

int cal_day_of_week(int year, int month, int day)
{
    static const int offsets[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (month < 1 || month > 12) {
        return 0;
    }
    if (month < 3) {
        year -= 1;
    }
    int dow = (year + year / 4 - year / 100 + year / 400 + offsets[month - 1] + day) % 7;
    if (dow < 0) {
        dow += 7;
    }
    return dow;
}

bool cal_is_valid_date(int year, int month, int day) {
    if (year < CAL_MIN_YEAR || year > CAL_MAX_YEAR) {
        return false;
    }
    int max_day = cal_days_in_month(year, month);
    if (max_day == 0 || day < 1 || day > max_day) {
        return false;
    }
    return true;
}

bool cal_is_valid_month_day(int month, int day) {
    int max_day = cal_days_in_month(2024, month);
    if (max_day == 0 || day < 1 || day > max_day) {
        return false;
    }
    return true;
}

static int64_t civil_to_days(int y, int m, int d) {
    int64_t yr = (int64_t)y;
    if (m <= 2) {
        yr -= 1;
    }
    int64_t era;
    if (yr >= 0) {
        era = yr / 400;
    } else {
        era = (yr - 399) / 400;
    }
    int64_t yoe = yr - era * 400;
    int m_adj = m;
    if (m > 2) {
        m_adj -= 3;
    } else {
        m_adj += 9;
    }
    int64_t doy = (153 * (int64_t)m_adj + 2) / 5 + (int64_t)d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void days_to_civil(int64_t z, int *out_y, int *out_m, int *out_d) {
    z += 719468;
    int64_t era;
    if (z >= 0) {
        era = z / 146097;
    } else {
        era = (z - 146096) / 146097;
    }
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1;
    int64_t m = mp;
    if (mp < 10) {
        m += 3;
    } else {
        m -= 9;
    }
    if (m <= 2) {
        y += 1;
    }
    *out_y = (int)y;
    *out_m = (int)m;
    *out_d = (int)d;
}

void cal_shift_days(int year, int month, int day,
                    int delta_days,
                    int *out_y, int *out_m, int *out_d)
{
    if (!out_y || !out_m || !out_d || !cal_is_valid_date(year, month, day)) {
        return;
    }
    int64_t min_d = civil_to_days(CAL_MIN_YEAR, 1, 1);
    int64_t max_d = civil_to_days(CAL_MAX_YEAR, 12, 31);
    int64_t target = civil_to_days(year, month, day) + (int64_t)delta_days;
    if (target < min_d) {
        target = min_d;
    } else if (target > max_d) {
        target = max_d;
    }
    days_to_civil(target, out_y, out_m, out_d);
}

char *cal_default_notes_path(void) {
    const char *data_dir = g_get_user_data_dir();
    return g_build_filename(data_dir, "waybar", "calendar-notes.tsv", NULL);
}

static char *sanitize_text(const char *raw, size_t max_len, bool single_line,
                           const char *empty_msg, char **out_err)
{
    if (!raw || !g_utf8_validate(raw, -1, NULL)) {
        set_err(out_err, "Invalid UTF-8 text");
        return NULL;
    }

    size_t raw_len = strlen(raw);
    if (raw_len > max_len * 2u) {
        set_err(out_err, "Text exceeds maximum length");
        return NULL;
    }

    char *clean = g_malloc(raw_len + 1u);
    size_t w = 0;
    for (size_t i = 0; i < raw_len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\t') {
            clean[w++] = ' ';
            continue;
        }
        if (c == '\n' && single_line) {
            clean[w++] = ' ';
            continue;
        }
        if (c < 0x20 && c != '\n') {
            continue;
        }
        if (c == 0x7F) {
            continue;
        }
        clean[w++] = (char)c;
    }
    clean[w] = '\0';

    size_t start = 0;
    while (start < w && (clean[start] == ' ' || clean[start] == '\n')) {
        start++;
    }
    size_t end = w;
    while (end > start && (clean[end - 1] == ' ' || clean[end - 1] == '\n')) {
        end--;
    }

    size_t trimmed_len = end - start;
    if (trimmed_len == 0) {
        g_free(clean);
        set_err(out_err, empty_msg);
        return NULL;
    }
    if (trimmed_len > max_len) {
        g_free(clean);
        set_err(out_err, "Text exceeds maximum byte limit");
        return NULL;
    }

    if (start > 0) {
        memmove(clean, clean + start, trimmed_len);
    }
    clean[trimmed_len] = '\0';
    return clean;
}

static void append_escaped_tsv(GString *out, const char *s)
{
    if (!s) {
        return;
    }
    for (const char *p = s; *p != '\0'; p++) {
        if (*p == '\\') {
            g_string_append(out, "\\\\");
        } else if (*p == '\n') {
            g_string_append(out, "\\n");
        } else if (*p == '\t') {
            g_string_append(out, "\\t");
        } else {
            g_string_append_c(out, *p);
        }
    }
}

static char *unescape_tsv(const char *src)
{
    if (!src) {
        return NULL;
    }
    size_t len = strlen(src);
    char *out = g_malloc(len + 1u);
    size_t w = 0;

    for (size_t i = 0; i < len; i++) {
        if (src[i] == '\\' && i + 1u < len) {
            char next = src[i + 1u];
            if (next == 'n') {
                out[w++] = '\n';
                i++;
                continue;
            }
            if (next == 't') {
                out[w++] = '\t';
                i++;
                continue;
            }
            if (next == '\\') {
                out[w++] = '\\';
                i++;
                continue;
            }
        }
        out[w++] = src[i];
    }
    out[w] = '\0';
    return out;
}

static bool parse_iso_date(const char *s, int *out_y, int *out_m, int *out_d) {
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    int m = (s[5] - '0') * 10 + (s[6] - '0');
    int d = (s[8] - '0') * 10 + (s[9] - '0');
    if (!cal_is_valid_date(y, m, d)) {
        return false;
    }
    *out_y = y;
    *out_m = m;
    *out_d = d;
    return true;
}

static bool parse_month_day(const char *s, int *out_m, int *out_d) {
    if (!s || strlen(s) != 5 || s[2] != '-') {
        return false;
    }
    if (s[0] < '0' || s[0] > '9' || s[1] < '0' || s[1] > '9' ||
        s[3] < '0' || s[3] > '9' || s[4] < '0' || s[4] > '9') {
        return false;
    }
    int m = (s[0] - '0') * 10 + (s[1] - '0');
    int d = (s[3] - '0') * 10 + (s[4] - '0');
    if (!cal_is_valid_month_day(m, d)) {
        return false;
    }
    *out_m = m;
    *out_d = d;
    return true;
}

static bool write_all_fd(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        off += (size_t)n;
    }
    return true;
}

bool cal_store_save(CalNoteStore *store, char **out_err) {
    if (!store || !store->path) {
        set_err(out_err, "Invalid note store");
        return false;
    }

    char *dir = g_path_get_dirname(store->path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_free(dir);
        set_err(out_err, "Failed to create notes directory");
        return false;
    }
    g_free(dir);

    GString *buf = g_string_new("#CAL_NOTES_V2\n");

    for (guint i = 0; i < store->holidays->len; i++) {
        const CalHoliday *h = &g_array_index(store->holidays, CalHoliday, i);
        g_string_append_printf(buf, "HOLIDAY\t%02d-%02d\t", h->month, h->day);
        append_escaped_tsv(buf, h->name);
        g_string_append_c(buf, '\n');
    }

    for (guint i = 0; i < store->notes->len; i++) {
        const CalNote *n = &g_array_index(store->notes, CalNote, i);
        g_string_append_printf(buf, "NOTE\t%04d-%02d-%02d\t", n->year, n->month, n->day);
        append_escaped_tsv(buf, n->text);
        g_string_append_c(buf, '\n');
    }

    char *tmp_path = g_strdup_printf("%s.tmp.XXXXXX", store->path);
    int fd = g_mkstemp_full(tmp_path, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        g_free(tmp_path);
        g_string_free(buf, TRUE);
        set_err(out_err, "Failed to create temporary notes file");
        return false;
    }

    bool ok = write_all_fd(fd, buf->str, buf->len);
    g_string_free(buf, TRUE);

    if (ok && fsync(fd) != 0) {
        ok = false;
    }
    if (close(fd) != 0) {
        ok = false;
    }
    if (ok && g_rename(tmp_path, store->path) != 0) {
        ok = false;
    }
    if (!ok) {
        g_unlink(tmp_path);
        set_err(out_err, "Failed to save notes file");
    }
    g_free(tmp_path);
    return ok;
}

static bool load_store_file(CalNoteStore *store, char **out_err) {
    int fd = open(store->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP) {
            set_err(out_err, "Notes path must not be a symlink");
        } else {
            set_err(out_err, "Failed to open notes file");
        }
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        set_err(out_err, "Notes path is not a regular file");
        return false;
    }
    if (st.st_size < 0 || st.st_size > (off_t)CAL_MAX_FILE_BYTES) {
        close(fd);
        set_err(out_err, "Notes file exceeds maximum size");
        return false;
    }

    size_t fsize = (size_t)st.st_size;
    char *raw = g_malloc(fsize + 1u);
    size_t total = 0;
    while (total < fsize) {
        ssize_t n = read(fd, raw + total, fsize - total);
        if (n < 0) {
            if (errno == EINTR) { continue; }
            g_free(raw);
            close(fd);
            set_err(out_err, "Failed to read notes file");
            return false;
        }
        if (n == 0) { break; }
        total += (size_t)n;
    }
    close(fd);
    raw[total] = '\0';

    if (memchr(raw, '\0', total) != NULL) {
        g_free(raw);
        set_err(out_err, "Notes file contains invalid NUL byte");
        return false;
    }

    char *cur = raw;
    while (cur && *cur != '\0') {
        char *nl = strchr(cur, '\n');
        if (nl) { *nl = '\0'; }
        char *line = cur;
        if (nl) { cur = nl + 1; }
        else { cur = NULL; }

        size_t llen = strlen(line);
        if (llen > 0 && line[llen - 1u] == '\r') {
            line[llen - 1u] = '\0';
            llen--;
        }
        if (llen == 0 || line[0] == '#') {
            continue;
        }

        if (strncmp(line, "DEFAULT\t", 8) == 0) {
            continue;
        }

        if (strncmp(line, "HOLIDAY\t", 8) == 0 && store->holidays->len < CAL_HOLIDAY_MAX_COUNT) {
            const char *md_part = line + 8;
            const char *tab2 = strchr(md_part, '\t');
            if (!tab2 || (size_t)(tab2 - md_part) != 5u) {
                continue;
            }
            char md_buf[6];
            memcpy(md_buf, md_part, 5);
            md_buf[5] = '\0';

            int m = 0;
            int d = 0;
            if (!parse_month_day(md_buf, &m, &d)) {
                continue;
            }

            char *unesc = unescape_tsv(tab2 + 1);
            char *clean = sanitize_text(unesc, CAL_HOLIDAY_MAX_TEXT, true, "Holiday name cannot be empty", NULL);
            g_free(unesc);
            if (!clean) { continue; }

            CalHoliday hitem;
            hitem.id = store->next_id++;
            hitem.month = m;
            hitem.day = d;
            hitem.name = clean;
            g_array_append_val(store->holidays, hitem);
            continue;
        }

        if (strncmp(line, "NOTE\t", 5) == 0 && store->notes->len < CAL_NOTE_MAX_COUNT) {
            const char *date_part = line + 5;
            const char *tab2 = strchr(date_part, '\t');
            if (!tab2 || (size_t)(tab2 - date_part) != 10u) {
                continue;
            }
            char date_buf[11];
            memcpy(date_buf, date_part, 10);
            date_buf[10] = '\0';

            int y = 0;
            int m = 0;
            int d = 0;
            if (!parse_iso_date(date_buf, &y, &m, &d)) {
                continue;
            }

            char *unesc = unescape_tsv(tab2 + 1);
            char *clean = sanitize_text(unesc, CAL_NOTE_MAX_TEXT, false, "Note cannot be empty", NULL);
            g_free(unesc);
            if (!clean) { continue; }

            CalNote item;
            item.id = store->next_id++;
            item.year = y;
            item.month = m;
            item.day = d;
            item.text = clean;
            g_array_append_val(store->notes, item);
        }
    }

    g_free(raw);
    return true;
}

CalNoteStore *cal_store_open(const char *path_override, char **out_err)
{
    CalNoteStore *store = g_new0(CalNoteStore, 1);
    if (path_override && path_override[0] != '\0') {
        store->path = g_strdup(path_override);
    } else {
        store->path = cal_default_notes_path();
    }
    store->notes = g_array_new(FALSE, TRUE, sizeof(CalNote));
    g_array_set_clear_func(store->notes, cal_note_clear);
    store->holidays = g_array_new(FALSE, TRUE, sizeof(CalHoliday));
    g_array_set_clear_func(store->holidays, cal_holiday_clear);
    store->next_id = 1;

    GStatBuf link_st;
    if (g_lstat(store->path, &link_st) != 0) {
        if (errno != ENOENT) {
            set_err(out_err, "Failed to inspect notes path");
            cal_store_close(store);
            return NULL;
        }
        if (!cal_store_save(store, out_err)) {
            cal_store_close(store);
            return NULL;
        }
        return store;
    }

    if (!load_store_file(store, out_err)) {
        cal_store_close(store);
        return NULL;
    }
    return store;
}

void cal_store_close(CalNoteStore *store)
{
    if (!store) {
        return;
    }
    if (store->notes) {
        g_array_free(store->notes, TRUE);
    }
    if (store->holidays) {
        g_array_free(store->holidays, TRUE);
    }
    g_free(store->path);
    g_free(store);
}

uint64_t cal_store_add_note(CalNoteStore *store, int year, int month, int day,
                            const char *text, char **out_err)
{
    if (!store || !cal_is_valid_date(year, month, day)) {
        set_err(out_err, "Invalid date");
        return 0;
    }
    if (store->notes->len >= CAL_NOTE_MAX_COUNT) {
        set_err(out_err, "Maximum note count reached");
        return 0;
    }

    char *clean = sanitize_text(text, CAL_NOTE_MAX_TEXT, false, "Note cannot be empty", out_err);
    if (!clean) { return 0; }

    CalNote item;
    item.id = store->next_id++;
    item.year = year;
    item.month = month;
    item.day = day;
    item.text = clean;
    g_array_append_val(store->notes, item);

    if (!cal_store_save(store, out_err)) {
        g_array_remove_index(store->notes, store->notes->len - 1u);
        store->next_id--;
        return 0;
    }
    return item.id;
}

static gint find_note_index(const CalNoteStore *store, uint64_t id)
{
    for (guint i = 0; i < store->notes->len; i++) {
        const CalNote *n = &g_array_index(store->notes, CalNote, i);
        if (n->id == id) { return (gint)i; }
    }
    return -1;
}

static gint find_holiday_index(const CalNoteStore *store, uint64_t id)
{
    for (guint i = 0; i < store->holidays->len; i++) {
        const CalHoliday *h = &g_array_index(store->holidays, CalHoliday, i);
        if (h->id == id) { return (gint)i; }
    }
    return -1;
}

bool cal_store_edit_note(CalNoteStore *store, uint64_t id,
                         const char *text, char **out_err)
{
    if (!store || id == 0) {
        set_err(out_err, "Invalid note");
        return false;
    }
    gint idx = find_note_index(store, id);
    if (idx < 0) {
        set_err(out_err, "Note not found");
        return false;
    }

    char *clean = sanitize_text(text, CAL_NOTE_MAX_TEXT, false, "Note cannot be empty", out_err);
    if (!clean) { return false; }

    CalNote *n = &g_array_index(store->notes, CalNote, (guint)idx);
    char *old_text = n->text;
    n->text = clean;

    if (!cal_store_save(store, out_err)) {
        n->text = old_text;
        g_free(clean);
        return false;
    }
    g_free(old_text);
    return true;
}

bool cal_store_delete_note(CalNoteStore *store, uint64_t id, char **out_err)
{
    if (!store || id == 0) {
        set_err(out_err, "Invalid note");
        return false;
    }
    gint idx = find_note_index(store, id);
    if (idx < 0) {
        set_err(out_err, "Note not found");
        return false;
    }

    CalNote *target = &g_array_index(store->notes, CalNote, (guint)idx);
    CalNote backup = *target;
    target->text = NULL;
    g_array_remove_index(store->notes, (guint)idx);

    if (!cal_store_save(store, out_err)) {
        g_array_insert_val(store->notes, (guint)idx, backup);
        return false;
    }
    g_free(backup.text);
    return true;
}

uint64_t cal_store_add_holiday(CalNoteStore *store, int month, int day,
                               const char *name, char **out_err)
{
    if (!store || !cal_is_valid_month_day(month, day)) {
        set_err(out_err, "Invalid holiday date");
        return 0;
    }
    if (store->holidays->len >= CAL_HOLIDAY_MAX_COUNT) {
        set_err(out_err, "Maximum holiday count reached");
        return 0;
    }

    char *clean = sanitize_text(name, CAL_HOLIDAY_MAX_TEXT, true, "Holiday name cannot be empty", out_err);
    if (!clean) {
        return 0;
    }

    CalHoliday item;
    item.id = store->next_id++;
    item.month = month;
    item.day = day;
    item.name = clean;
    g_array_append_val(store->holidays, item);

    if (!cal_store_save(store, out_err)) {
        g_array_remove_index(store->holidays, store->holidays->len - 1u);
        store->next_id--;
        return 0;
    }
    return item.id;
}

bool cal_store_edit_holiday(CalNoteStore *store, uint64_t id,
                            const char *name, char **out_err)
{
    if (!store || id == 0) {
        set_err(out_err, "Invalid holiday");
        return false;
    }
    gint idx = find_holiday_index(store, id);
    if (idx < 0) {
        set_err(out_err, "Holiday not found");
        return false;
    }

    char *clean = sanitize_text(name, CAL_HOLIDAY_MAX_TEXT, true, "Holiday name cannot be empty", out_err);
    if (!clean) { return false; }

    CalHoliday *h = &g_array_index(store->holidays, CalHoliday, (guint)idx);
    char *old_name = h->name;
    h->name = clean;

    if (!cal_store_save(store, out_err)) {
        h->name = old_name;
        g_free(clean);
        return false;
    }
    g_free(old_name);
    return true;
}

bool cal_store_delete_holiday(CalNoteStore *store,
                              uint64_t id,
                              char **out_err)
{
    if (!store || id == 0) {
        set_err(out_err, "Invalid holiday");
        return false;
    }
    gint idx = find_holiday_index(store, id);
    if (idx < 0) {
        set_err(out_err, "Holiday not found");
        return false;
    }

    CalHoliday *target = &g_array_index(store->holidays, CalHoliday, (guint)idx);
    CalHoliday backup = *target;
    target->name = NULL;
    g_array_remove_index(store->holidays, (guint)idx);

    if (!cal_store_save(store, out_err)) {
        g_array_insert_val(store->holidays, (guint)idx, backup);
        return false;
    }
    g_free(backup.name);
    return true;
}

uint32_t cal_store_month_mask(const CalNoteStore *store, int year, int month) {
    if (!store) { return 0u; }
    uint32_t mask = 0u;
    for (guint i = 0; i < store->notes->len; i++) {
        const CalNote *n = &g_array_index(store->notes, CalNote, i);
        if (n->year == year && n->month == month && n->day >= 1 && n->day <= 31) {
            mask |= (1u << (uint32_t)n->day);
        }
    }
    return mask;
}

uint32_t cal_store_month_holiday_mask(const CalNoteStore *store,
                                      int year, int month)
{
    if (!store) { return 0u; }
    int md = cal_days_in_month(year, month);
    if (md <= 0) { return 0u; }
    uint32_t mask = 0u;
    for (guint i = 0; i < store->holidays->len; i++) {
        const CalHoliday *h = &g_array_index(store->holidays, CalHoliday, i);
        if (h->month == month && h->day >= 1 && h->day <= md) {
            mask |= (1u << (uint32_t)h->day);
        }
    }
    return mask;
}

void cal_store_get_day_notes(const CalNoteStore *store,
                             int year, int month, int day,
                             GPtrArray *out_notes)
{
    if (!out_notes) { return; }
    g_ptr_array_set_size(out_notes, 0);
    if (!store) { return; }
    for (guint i = 0; i < store->notes->len; i++) {
        const CalNote *n = &g_array_index(store->notes, CalNote, i);
        if (n->year == year && n->month == month && n->day == day) {
            g_ptr_array_add(out_notes, (gpointer)n);
        }
    }
}

void cal_store_get_day_holidays(const CalNoteStore *store, int month, int day,
                                GPtrArray *out_holidays)
{
    if (!out_holidays) { return; }
    g_ptr_array_set_size(out_holidays, 0);
    if (!store) { return; }
    for (guint i = 0; i < store->holidays->len; i++) {
        const CalHoliday *h = &g_array_index(store->holidays, CalHoliday, i);
        if (h->month == month && h->day == day) {
            g_ptr_array_add(out_holidays, (gpointer)h);
        }
    }
}

