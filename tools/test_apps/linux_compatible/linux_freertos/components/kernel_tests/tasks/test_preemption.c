/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 Unit tests for FreeRTOS preemption
*/

#include <esp_types.h>
#include <stdio.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "freertos/idf_additions.h"
#include "unity.h"
#include "sdkconfig.h"

/*
 * Test: A lower-priority task must be able to run and send data to a queue
 * when the higher-priority task yields (blocks).
 *
 * Pattern: The lower-priority task blocks on a semaphore until told to proceed,
 * then sends to a queue. The higher-priority task gives the semaphore and
 * immediately blocks on the queue receive.
 */

static void task_send_to_queue(void *param)
{
    void **args = (void **)param;
    QueueHandle_t queue = (QueueHandle_t)args[0];
    SemaphoreHandle_t sem = (SemaphoreHandle_t)args[1];

    /* Block until the main task tells us to go */
    xSemaphoreTake(sem, portMAX_DELAY);

    uint32_t value = 42;
    xQueueSendToBack(queue, &value, 0);

    /* Stay alive until deleted */
    vTaskSuspend(NULL);
}

TEST_CASE("Yield from lower priority task, same CPU", "[freertos]")
{
    for (int i = 0; i < 3; i++) {
        TaskHandle_t sender_task;
        QueueHandle_t queue = xQueueCreate(1, sizeof(uint32_t));
        SemaphoreHandle_t sem = xSemaphoreCreateBinary();
        void *args[2] = { queue, sem };

        /* Lower-priority task blocks on the semaphore */
        xTaskCreatePinnedToCore(task_send_to_queue, "YIELD", 2048, args,
                                CONFIG_UNITY_FREERTOS_PRIORITY - 1, &sender_task,
                                CONFIG_UNITY_FREERTOS_CPU);

        /* Let the task start and block on the semaphore */
        vTaskDelay(pdMS_TO_TICKS(10));

        /* Give the semaphore — the lower-priority task won't run yet because
         * we (higher priority) are still ready. Then block on queue receive,
         * which yields the CPU to the lower-priority task. */
        xSemaphoreGive(sem);

        uint32_t received;
        TEST_ASSERT(xQueueReceive(queue, &received, pdMS_TO_TICKS(100)));
        TEST_ASSERT_EQUAL(42, received);

        vTaskDelete(sender_task);
        vQueueDelete(queue);
        vSemaphoreDelete(sem);
    }
}

/*
 * Test: The tick switches between busy tasks of the same priority that never call the
 * kernel, and a task's code runs only while it is the current task.
 */

#define BUSY_TASKS 3

static volatile uint32_t s_busy_off_cpu;
static volatile uint32_t s_busy_rounds[BUSY_TASKS];

static void busy_task(void *arg)
{
    const int index = (int)(intptr_t)arg;
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    while (1) {
        if (xTaskGetCurrentTaskHandle() != self) {
            s_busy_off_cpu++;
        }
        s_busy_rounds[index]++;
    }
}

TEST_CASE("Tick switches busy tasks of the same priority, one at a time", "[freertos]")
{
    TaskHandle_t tasks[BUSY_TASKS];
    s_busy_off_cpu = 0;
    for (int i = 0; i < BUSY_TASKS; i++) {
        s_busy_rounds[i] = 0;
        TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(busy_task, "busy", 4096, (void *)(intptr_t)i,
                                              CONFIG_UNITY_FREERTOS_PRIORITY - 1, &tasks[i]));
    }

    vTaskDelay(pdMS_TO_TICKS(500));

    for (int i = 0; i < BUSY_TASKS; i++) {
        vTaskDelete(tasks[i]);
    }
    for (int i = 0; i < BUSY_TASKS; i++) {
        printf("busy task %d: %" PRIu32 " rounds\n", i, s_busy_rounds[i]);
        TEST_ASSERT_NOT_EQUAL(0, s_busy_rounds[i]);
    }
    TEST_ASSERT_EQUAL(0, s_busy_off_cpu);
}

/*
 * Test: A task the tick wakes preempts a lower-priority task that never calls the kernel,
 * which then makes no progress until the higher-priority task blocks again.
 */

static volatile uint32_t s_spins;

static void spinning_task(void *arg)
{
    (void)arg;
    while (1) {
        s_spins++;
    }
}

TEST_CASE("Tick-woken task preempts a busy lower-priority task", "[freertos]")
{
    TaskHandle_t spinner;
    s_spins = 0;
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(spinning_task, "spinner", 4096, NULL,
                                          CONFIG_UNITY_FREERTOS_PRIORITY - 1, &spinner));

    for (int i = 0; i < 10; i++) {
        const TickType_t before = xTaskGetTickCount();
        vTaskDelay(5);
        TEST_ASSERT_UINT32_WITHIN(1, 5, xTaskGetTickCount() - before);

        /* Busy for two ticks without calling the kernel: the spinner must not run */
        const uint32_t spins = s_spins;
        const TickType_t until = xTaskGetTickCount() + 2;
        while (xTaskGetTickCount() < until) {
        }
        TEST_ASSERT_EQUAL(spins, s_spins);
    }
    TEST_ASSERT_NOT_EQUAL(0, s_spins);

    vTaskDelete(spinner);
}
