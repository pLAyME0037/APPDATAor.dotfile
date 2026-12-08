#ifndef CALENDAR_NOTES_H
#define CALENDAR_NOTES_H

#include <glib.h>
#include <stdbool.h>
#include <stdint.h>

#define CAL_MIN_YEAR 1900
#define CAL_MAX_YEAR 9999
#define CAL_NOTE_MAX_TEXT 4096
#define CAL_NOTE_MAX_COUNT 4096
#define CAL_HOLIDAY_MAX_TEXT 256
#define CAL_HOLIDAY_MAX_COUNT 1024

typedef struct {
    uint64_t id;
    int year;
    int month;
    int day;
    char *text;
} CalNote;

typedef struct {
    uint64_t id;
    int month;
    int day;
    char *name;
} CalHoliday;

typedef struct {
    char *path;
    GArray *notes;
    GArray *holidays;
    uint64_t next_id;
} CalNoteStore;

bool cal_is_leap_year(int year);
int cal_days_in_month(int year, int month);
int cal_day_of_week(int year, int month, int day);
int cal_iso_weekday(int year, int month, int day);
int cal_iso_week_number(int year, int month, int day);
bool cal_is_valid_date(int year, int month, int day);
bool cal_is_valid_month_day(int month, int day);
void cal_shift_days(int year, int month, int day, int delta_days, int *out_y, int *out_m, int *out_d);

char *cal_default_notes_path(void);
CalNoteStore *cal_store_open(const char *path_override, char **out_err);
void cal_store_close(CalNoteStore *store);
bool cal_store_save(CalNoteStore *store, char **out_err);

uint64_t cal_store_add_note(CalNoteStore *store, int year, int month, int day,
                            const char *text, char **out_err);
bool cal_store_edit_note(CalNoteStore *store, uint64_t id,
                         const char *text, char **out_err);
bool cal_store_delete_note(CalNoteStore *store, uint64_t id, char **out_err);

uint64_t cal_store_add_holiday(CalNoteStore *store, int month, int day,
                               const char *name, char **out_err);
bool cal_store_edit_holiday(CalNoteStore *store, uint64_t id,
                            const char *name, char **out_err);
bool cal_store_delete_holiday(CalNoteStore *store, uint64_t id, char **out_err);

uint32_t cal_store_month_mask(const CalNoteStore *store, int year, int month);
uint32_t cal_store_month_holiday_mask(const CalNoteStore *store, int year, int month);
void cal_store_get_day_notes(const CalNoteStore *store, int year, int month, int day,
                             GPtrArray *out_notes);
void cal_store_get_day_holidays(const CalNoteStore *store, int month, int day,
                                GPtrArray *out_holidays);

#endif
