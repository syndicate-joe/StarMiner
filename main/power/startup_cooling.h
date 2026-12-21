#ifndef STARTUP_COOLING_H
#define STARTUP_COOLING_H

#include "global_state.h"

#define STARTUP_COOLING_POLL_MS 250
#define STARTUP_AMBIENT_SAMPLE_DELAY_MS 200

typedef enum { STARTUP_STATUS_NONE, STARTUP_STATUS_COOLING, STARTUP_STATUS_VOLTAGE_SCREENING, STARTUP_STATUS_STARTING } startup_status_t;
typedef struct {
    startup_status_t status;
    float frequency_mhz;
    uint16_t voltage_mv;
    float asic_temp_c;
} startup_status_snapshot_t;

// UI-only snapshot, shared by the screen and Web info. No I/O or new control state.
startup_status_snapshot_t startup_status_get(const GlobalState *state);
const char *startup_status_name(startup_status_t status);

// Establish cold hardware and one boot cooling tick after peripheral init. PT is skipped.
esp_err_t startup_cooling_begin(GlobalState *state, esp_err_t peripherals_status);
// Normal/online FT capture waits for networking. Offline FT2 keeps its network-free flow.
// Runs in the power task; true means cooling took control for this cycle.
// While normal operation sleeps, capture can progress under the sleep fan policy.
bool startup_cooling_poll(GlobalState *state);
bool startup_cooling_blocks_power(const GlobalState *state);
bool startup_cooling_wait(GlobalState *state);
// Preserve the specific temperature-condition fault across both aging startup paths.
void startup_cooling_report_failure(GlobalState *state);
bool startup_cooling_is_starting(const GlobalState *state);
void startup_cooling_finish_startup(GlobalState *state);
float startup_cooling_get_initial(const GlobalState *state);

#endif
