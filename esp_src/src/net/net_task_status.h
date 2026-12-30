#ifndef NET_TASK_STATUS_H
#define NET_TASK_STATUS_H

// The network task's state, for status output (esp -v), without the job
// and result types of net_task.h and what they bring in.

#include <stdint.h>

// A job is running, or its result waits for its owner.
bool net_task_busy(void);
// The least stack left free in the task so far, in bytes (sizing).
uint32_t net_task_stack_free(void);

#endif // NET_TASK_STATUS_H
