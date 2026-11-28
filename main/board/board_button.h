#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize the push-to-talk MIC button GPIO (BOARD_MIC_BUTTON_GPIO)
 * with internal pull-up enabled (active-LOW).
 */
esp_err_t board_button_init(void);

/**
 * Returns true if the button GPIO is initialized.
 */
bool board_button_is_ready(void);

/**
 * Read immediate (non-debounced) button pressed state.
 */
bool board_button_is_pressed_raw(void);

/**
 * Reset the software debounce state machine to the current GPIO level.
 */
void board_button_debounce_reset(void);

/**
 * Poll button state with time-based software debounce (BOARD_MIC_BUTTON_DEBOUNCE_MS).
 * Returns the debounced pressed state (also written to *pressed_out if non-NULL).
 * Sets *changed_out = true only on a debounced state transition.
 */
bool board_button_poll_debounced(bool *pressed_out, bool *changed_out);

#ifdef __cplusplus
}
#endif
