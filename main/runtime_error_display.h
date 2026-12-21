#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// Display-only classification from protocol_yaml/modules/errors.yaml runtime_work.
// Keep in sync with runtime-error-display.ts; checked by test/host/runtime_error_display.
// Unknown codes are not classified as faults. Full API/MQTT snapshots are unchanged.
static inline bool runtime_error_display_is_fault(const char *code)
{
    static const char *const fault_codes[] = {
        "31001", "31101", "31104", "31201", "31301", "31303", "31304", "31401",
        "31601", "31602", "31606", "31607", "32001", "32002", "32005",
        "33001", "33002", "33003", "33004", "33005", "33006",
        "35001", "35002", "37003",
    };
    if (code == NULL) return false;
    for (size_t i = 0; i < sizeof(fault_codes) / sizeof(fault_codes[0]); ++i) {
        if (strcmp(code, fault_codes[i]) == 0) return true;
    }
    return false;
}
