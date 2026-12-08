/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy as an app (dialog_georgie.c): the CB radio's LCD on the main screen, with its own buttons
 */
#pragma once

#include "dialog.h"

#ifdef __cplusplus
extern "C" {
#endif

extern dialog_t *dialog_georgie;

/* The theme again in the colour set, the app (if open) put back on it */
void dialog_georgie_retheme(void);

/* The buttons' texts and marks as the settings are now, and the page for the scan while it runs (georgie_panel.c calls it
 * when one of them changes) */
void dialog_georgie_sync(void);

#ifdef __cplusplus
}
#endif
