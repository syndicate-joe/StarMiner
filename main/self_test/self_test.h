#ifndef SELF_TEST_H_
#define SELF_TEST_H_

typedef enum {
    SELF_TEST_BOOT_REQUEST_NONE = 0,
    SELF_TEST_BOOT_REQUEST_FACTORY,
    SELF_TEST_BOOT_REQUEST_ONLINE_AGING,
    SELF_TEST_BOOT_REQUEST_OFFLINE_AGING,
} self_test_boot_request_t;

bool self_test(void *pvParameters, self_test_boot_request_t boot_request);
void give_self_test_start_signal();
void give_self_test_sn_signal();
void give_self_test_confirm_signal();

#endif
