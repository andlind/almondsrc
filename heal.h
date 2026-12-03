#ifndef ALMOND_HEAL_H
#define ALMOND_HEAL_H

#include <stdbool.h>

#include "data.h"

int heal_reload_config(void);
void heal_set_reload_in_progress(bool in_progress);
void heal_check_result(PluginItem *item, int previous_state, bool had_previous, bool allow_heal);
/* The scheduler owns *name on success. */
bool heal_take_recheck(int *id, char **name);
void heal_invalidate_checks(void);
void heal_free(void);

extern bool log_heal_command;

#endif
