/*
 * SPDX-FileCopyrightText: 2010-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <assert.h>
#include "esp_private/log_lock.h"

static pthread_mutex_t mutex1 = PTHREAD_MUTEX_INITIALIZER;

/* The FreeRTOS linux port, when there is one, defers task switches while the mutex is held: a
 * task it switched out holding the mutex would strand it, as one waiting on it looks runnable to
 * FreeRTOS. Without the port these do nothing. They are weak definitions rather than weak
 * references, which Mach-O does not leave unresolved. */
__attribute__((weak)) void vPortDeferSwitches(void)
{
}

__attribute__((weak)) void vPortAllowSwitches(void)
{
}

void esp_log_impl_lock(void)
{
    vPortDeferSwitches();
    int result = pthread_mutex_lock(&mutex1);
    assert(result == 0);
    (void) result;
}

bool esp_log_impl_lock_timeout(void)
{
    esp_log_impl_lock();
    return true;
}

void esp_log_impl_unlock(void)
{
    int result = pthread_mutex_unlock(&mutex1);
    assert(result == 0);
    (void) result;
    vPortAllowSwitches();
}
