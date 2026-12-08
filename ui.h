#pragma once
#include <stdbool.h>

bool ui_begin(const char *title);
bool ui_active(void);
void ui_row(bool focused, const char *label, const char *value);
void ui_tabs(const char *const *names, unsigned count, unsigned selected, unsigned hidden);
void ui_note(const char *text);
void ui_footer(const char *controls);
void ui_present(void);
void ui_close(void);
void ui_suspend(void);
void ui_console(void);
void ui_shutdown(void);
