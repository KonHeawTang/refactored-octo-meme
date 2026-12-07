#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

// [E1 RTOS] Create a task pinned to a core with an explicit priority and stack; abort on failure and log it as [RTOS].
inline void startTaskChecked(TaskFunction_t fn, const char *name, uint32_t stack,
                             UBaseType_t priority, TaskHandle_t *handle, BaseType_t core) {
  if (xTaskCreatePinnedToCore(fn, name, stack, nullptr, priority, handle, core) != pdPASS) {
    Serial.printf("Task allocation failed: %s\n", name);
    abort();
  }
  Serial.printf("[RTOS] %s core=%d priority=%u stack=%luB\n",
                name, (int)core, (unsigned)priority, (unsigned long)stack);
}

// [E1 RTOS] Log each task's minimum free stack (high-water mark) to check stack sizing.
inline void logTaskStack(const char *name, TaskHandle_t task) {
  if (task) Serial.printf("[RTOS] %s min_free_stack=%luB\n",
                         name, (unsigned long)uxTaskGetStackHighWaterMark(task));
}
