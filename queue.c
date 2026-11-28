#include "tatkal.h"

#include <string.h>

#define AGING_THRESHOLD_MS 200U

int queue_init(TaskQueue *queue) {
    memset(queue, 0, sizeof(*queue));

    if (pthread_mutex_init(&queue->lock, NULL) != 0 ||
        pthread_cond_init(&queue->not_empty, NULL) != 0 ||
        pthread_cond_init(&queue->not_full, NULL) != 0) {
        return -1;
    }
    return 0;
}

void queue_destroy(TaskQueue *queue) {
    pthread_mutex_destroy(&queue->lock);
    pthread_cond_destroy(&queue->not_empty);
    pthread_cond_destroy(&queue->not_full);
}

static Priority valid_priority(Priority priority) {
    if (priority < PRIORITY_GENERAL || priority > PRIORITY_HIGH) {
        return PRIORITY_GENERAL;
    }
    return priority;
}

static void update_queue_high_water(TaskQueue *queue, Metrics *metrics) {
    pthread_mutex_lock(&metrics->lock);
    if ((uint64_t)queue->total > metrics->queue_high_water) {
        metrics->queue_high_water = queue->total;
    }
    pthread_mutex_unlock(&metrics->lock);
}

static void insert_request(TaskQueue *queue, BookingRequest request) {
    Priority priority = valid_priority(request.priority);

    queue->items[priority][queue->tail[priority]] = request;
    queue->tail[priority] = (queue->tail[priority] + 1) % QUEUE_CAPACITY;
    queue->count[priority]++;
    queue->total++;
}

/* Local IPC producers wait for space instead of discarding their request. */
int queue_push(TaskQueue *queue, BookingRequest request, Metrics *metrics) {
    pthread_mutex_lock(&queue->lock);
    while (queue->total == QUEUE_CAPACITY && !queue->stopping) {
        pthread_cond_wait(&queue->not_full, &queue->lock);
    }
    if (queue->stopping) {
        pthread_mutex_unlock(&queue->lock);
        return -1;
    }

    insert_request(queue, request);
    update_queue_high_water(queue, metrics);
    pthread_cond_signal(&queue->not_empty);
    pthread_mutex_unlock(&queue->lock);
    return 0;
}

/* TCP ingress must remain responsive, so a full queue rejects immediately. */
int queue_try_push(TaskQueue *queue, BookingRequest request, Metrics *metrics) {
    pthread_mutex_lock(&queue->lock);
    if (queue->stopping || queue->total == QUEUE_CAPACITY) {
        pthread_mutex_unlock(&queue->lock);
        return -1;
    }

    insert_request(queue, request);
    update_queue_high_water(queue, metrics);
    pthread_cond_signal(&queue->not_empty);
    pthread_mutex_unlock(&queue->lock);
    return 0;
}

/* Select the oldest aged request; otherwise use highest non-empty priority. */
static int choose_priority(TaskQueue *queue, uint64_t current_time,
                           int *was_aged) {
    uint64_t longest_wait = 0;
    int chosen = -1;

    *was_aged = 0;
    for (int priority = PRIORITY_GENERAL; priority <= PRIORITY_HIGH;
         priority++) {
        if (queue->count[priority] == 0) {
            continue;
        }
        uint64_t wait =
            current_time -
            queue->items[priority][queue->head[priority]].arrived_ms;
        if (wait >= AGING_THRESHOLD_MS && wait >= longest_wait) {
            longest_wait = wait;
            chosen = priority;
            *was_aged = 1;
        }
    }

    if (chosen != -1) {
        return chosen;
    }
    for (int priority = PRIORITY_HIGH; priority >= PRIORITY_GENERAL;
         priority--) {
        if (queue->count[priority] > 0) {
            return priority;
        }
    }
    return PRIORITY_GENERAL;
}

int queue_pop(TaskQueue *queue, BookingRequest *request, Metrics *metrics) {
    uint64_t current_time;
    uint64_t wait_time;
    int priority;
    int was_aged;

    pthread_mutex_lock(&queue->lock);
    while (queue->total == 0 && !queue->stopping) {
        pthread_cond_wait(&queue->not_empty, &queue->lock);
    }
    if (queue->total == 0) {
        pthread_mutex_unlock(&queue->lock);
        return -1;
    }

    current_time = now_ms();
    priority = choose_priority(queue, current_time, &was_aged);
    *request = queue->items[priority][queue->head[priority]];
    queue->head[priority] = (queue->head[priority] + 1) % QUEUE_CAPACITY;
    queue->count[priority]--;
    queue->total--;
    pthread_cond_signal(&queue->not_full);
    pthread_mutex_unlock(&queue->lock);

    wait_time = current_time - request->arrived_ms;
    pthread_mutex_lock(&metrics->lock);
    metrics->dispatched[priority]++;
    metrics->queue_wait_total_ms[priority] += wait_time;
    if (wait_time > metrics->queue_wait_max_ms[priority]) {
        metrics->queue_wait_max_ms[priority] = wait_time;
    }
    if (was_aged) {
        metrics->aged_promotions++;
    }
    pthread_mutex_unlock(&metrics->lock);
    return 0;
}

void queue_stop(TaskQueue *queue) {
    pthread_mutex_lock(&queue->lock);
    queue->stopping = 1;
    pthread_cond_broadcast(&queue->not_empty);
    pthread_cond_broadcast(&queue->not_full);
    pthread_mutex_unlock(&queue->lock);
}
