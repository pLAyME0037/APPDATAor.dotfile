#include "notes.h"

#include <assert.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void cleanup_dir(const char *dir, const char *file) {
    if (file) { g_unlink(file); }
    if (dir) { g_rmdir(dir); }
}

int main(void) {
    assert(cal_is_leap_year(2000) == true);
    assert(cal_is_leap_year(2024) == true);
    assert(cal_is_leap_year(1900) == false);
    assert(cal_is_leap_year(2026) == false);

    assert(cal_days_in_month(2024, 2) == 29);
    assert(cal_days_in_month(2025, 2) == 28);
    assert(cal_day_of_week(2026, 12, 8) == 2);
    assert(cal_day_of_week(2000, 1, 1) == 6);
    assert(cal_iso_weekday(2026, 12, 7) == 0);
    assert(cal_iso_weekday(2026, 12, 8) == 1);
    assert(cal_iso_weekday(2026, 12, 13) == 6);

    assert(cal_iso_week_number(2026, 12, 8) == 50);
    assert(cal_iso_week_number(2023, 1, 1) == 52);
    assert(cal_iso_week_number(2021, 1, 1) == 53);
    assert(cal_iso_week_number(2024, 12, 30) == 1);

    assert(cal_is_valid_date(2026, 12, 8) == true);
    assert(cal_is_valid_date(2025, 2, 29) == false);
    assert(cal_is_valid_date(1899, 1, 1) == false);
    assert(cal_is_valid_month_day(2, 29) == true);
    assert(cal_is_valid_month_day(4, 31) == false);

    int sy = 0;
    int sm = 0;
    int sd = 0;
    cal_shift_days(2024, 2, 28, 2, &sy, &sm, &sd);
    assert(sy == 2024 && sm == 3 && sd == 1);
    cal_shift_days(2026, 1, 1, -1, &sy, &sm, &sd);
    assert(sy == 2025 && sm == 12 && sd == 31);

    char *tmp_dir = g_dir_make_tmp("waybar-cal-test-XXXXXX", NULL);
    assert(tmp_dir != NULL);
    char *db_path = g_build_filename(tmp_dir, "notes.tsv", NULL);

    char *err = NULL;
    CalNoteStore *store = cal_store_open(db_path, &err);
    assert(store != NULL);
    assert(err == NULL);

    GPtrArray *day_notes = g_ptr_array_new();
    GPtrArray *day_hols = g_ptr_array_new();
    cal_store_get_day_notes(store, 2024, 1, 1, day_notes);
    assert(day_notes->len == 0);
    cal_store_get_day_holidays(store, 1, 1, day_hols);
    assert(day_hols->len == 0);

    assert(cal_store_add_note(store, 2025, 2, 29, "bad date", &err) == 0);
    g_clear_pointer(&err, g_free);
    assert(cal_store_add_note(store, 2026, 12, 8, "  \n\t ", &err) == 0);
    g_clear_pointer(&err, g_free);
    assert(cal_store_add_holiday(store, 4, 31, "bad hol", &err) == 0);
    g_clear_pointer(&err, g_free);
    assert(cal_store_add_holiday(store, 12, 8, "  \n ", &err) == 0);
    g_clear_pointer(&err, g_free);

    uint64_t id1 = cal_store_add_note(store, 2026, 12, 8, "Line 1\nLine 2\\end", &err);
    assert(id1 != 0);
    assert(err == NULL);
    uint64_t id2 = cal_store_add_note(store, 2026, 12, 8, "Second note", &err);
    assert(id2 != 0 && id2 != id1);

    uint64_t hid1 = cal_store_add_holiday(store, 12, 8, "Custom\nHoliday", &err);
    assert(hid1 != 0);
    assert(err == NULL);
    uint64_t hid2 = cal_store_add_holiday(store, 2, 29, "Leap Holiday", &err);
    assert(hid2 != 0);

    uint32_t mask = cal_store_month_mask(store, 2026, 12);
    assert((mask & (1u << 8)) != 0u);
    assert((mask & (1u << 9)) == 0u);
    assert((cal_store_month_holiday_mask(store, 2026, 12) & (1u << 8)) != 0u);
    assert((cal_store_month_holiday_mask(store, 2099, 12) & (1u << 8)) != 0u);
    assert((cal_store_month_holiday_mask(store, 2024, 2) & (1u << 29)) != 0u);
    assert((cal_store_month_holiday_mask(store, 2025, 2) & (1u << 29)) == 0u);

    cal_store_close(store);
    store = cal_store_open(db_path, &err);
    assert(store != NULL);
    cal_store_get_day_notes(store, 2026, 12, 8, day_notes);
    assert(day_notes->len == 2);
    const CalNote *n0 = (const CalNote *)g_ptr_array_index(day_notes, 0);
    const CalNote *n1 = (const CalNote *)g_ptr_array_index(day_notes, 1);
    assert(strcmp(n0->text, "Line 1\nLine 2\\end") == 0);
    assert(strcmp(n1->text, "Second note") == 0);
    cal_store_get_day_holidays(store, 12, 8, day_hols);
    assert(day_hols->len == 1);
    const CalHoliday *h0 = (const CalHoliday *)g_ptr_array_index(day_hols, 0);
    assert(strcmp(h0->name, "Custom Holiday") == 0);

    assert(cal_store_edit_note(store, n0->id, "Edited note", &err) == true);
    assert(cal_store_edit_holiday(store, h0->id, "Renamed Holiday", &err) == true);
    cal_store_close(store);
    store = cal_store_open(db_path, &err);
    assert(store != NULL);
    cal_store_get_day_notes(store, 2026, 12, 8, day_notes);
    assert(day_notes->len == 2);
    n0 = (const CalNote *)g_ptr_array_index(day_notes, 0);
    assert(strcmp(n0->text, "Edited note") == 0);
    cal_store_get_day_holidays(store, 12, 8, day_hols);
    assert(day_hols->len == 1);
    h0 = (const CalHoliday *)g_ptr_array_index(day_hols, 0);
    assert(strcmp(h0->name, "Renamed Holiday") == 0);

    n1 = (const CalNote *)g_ptr_array_index(day_notes, 1);
    assert(cal_store_delete_note(store, n0->id, &err) == true);
    assert(cal_store_delete_note(store, n1->id, &err) == true);
    assert(cal_store_month_mask(store, 2026, 12) == 0u);

    assert(cal_store_delete_holiday(store, h0->id, &err) == true);
    cal_store_get_day_holidays(store, 2, 29, day_hols);
    assert(day_hols->len == 1);
    const CalHoliday *h_leap = (const CalHoliday *)g_ptr_array_index(day_hols, 0);
    assert(cal_store_delete_holiday(store, h_leap->id, &err) == true);
    assert(cal_store_month_holiday_mask(store, 2026, 12) == 0u);
    assert(cal_store_month_holiday_mask(store, 2024, 2) == 0u);

    cal_store_close(store);

    char *link_path = g_build_filename(tmp_dir, "link.tsv", NULL);
    assert(symlink(db_path, link_path) == 0);
    CalNoteStore *bad_store = cal_store_open(link_path, &err);
    assert(bad_store == NULL);
    g_clear_pointer(&err, g_free);
    g_unlink(link_path);
    g_free(link_path);

    g_ptr_array_free(day_hols, TRUE);
    g_ptr_array_free(day_notes, TRUE);
    cleanup_dir(tmp_dir, db_path);
    g_free(db_path);
    g_free(tmp_dir);

    printf("All calendar note tests passed.\n");
    return 0;
}
