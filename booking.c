#include "tatkal.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Return a monotonic timestamp for waiting-time and response-time metrics. */
uint64_t now_ms(void) {
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (uint64_t)timestamp.tv_sec * 1000U +
           (uint64_t)timestamp.tv_nsec / 1000000U;
}

int booking_init(BookingSystem *system) {
    memset(system, 0, sizeof(*system));
    if (pthread_mutex_init(&system->train_lock, NULL) != 0 ||
        pthread_mutex_init(&system->transaction_lock, NULL) != 0 ||
        pthread_mutex_init(&system->seen_lock, NULL) != 0) {
        return -1;
    }
    for (int train = 0; train < MAX_TRAINS; train++) {
        for (int berth = 0; berth < MAX_BERTHS; berth++) {
            if (pthread_rwlock_init(&system->berths[train][berth].lock, NULL) !=
                0) {
                return -1;
            }
        }
    }
    return 0;
}

void booking_destroy(BookingSystem *system) {
    for (int train = 0; train < MAX_TRAINS; train++) {
        for (int berth = 0; berth < MAX_BERTHS; berth++) {
            pthread_rwlock_destroy(&system->berths[train][berth].lock);
        }
    }
    pthread_mutex_destroy(&system->seen_lock);
    pthread_mutex_destroy(&system->transaction_lock);
    pthread_mutex_destroy(&system->train_lock);
    free(system->seen_ids);
}

/* Find the in-memory row for a train. Create it only when requested. */
static int find_train_slot(BookingSystem *system, int train_id, int create) {
    int slot = -1;

    pthread_mutex_lock(&system->train_lock);
    for (int index = 0; index < MAX_TRAINS; index++) {
        if (system->train_ids[index] == train_id) {
            slot = index;
            break;
        }
    }
    if (slot < 0 && create) {
        for (int index = 0; index < MAX_TRAINS; index++) {
            if (system->train_ids[index] == 0) {
                system->train_ids[index] = train_id;
                slot = index;
                break;
            }
        }
    }
    pthread_mutex_unlock(&system->train_lock);
    return slot;
}

/* A repeated request ID is rejected, making client retries idempotent. */
static int request_id_seen_or_add(BookingSystem *system, uint64_t request_id) {
    pthread_mutex_lock(&system->seen_lock);
    for (size_t index = 0; index < system->seen_count; index++) {
        if (system->seen_ids[index] == request_id) {
            pthread_mutex_unlock(&system->seen_lock);
            return 1;
        }
    }
    if (system->seen_count == system->seen_cap) {
        size_t new_capacity = system->seen_cap ? system->seen_cap * 2 : 128;
        uint64_t *grown_ids =
            realloc(system->seen_ids, new_capacity * sizeof(*grown_ids));
        if (grown_ids == NULL) {
            pthread_mutex_unlock(&system->seen_lock);
            return 1;
        }
        system->seen_ids = grown_ids;
        system->seen_cap = new_capacity;
    }
    system->seen_ids[system->seen_count++] = request_id;
    pthread_mutex_unlock(&system->seen_lock);
    return 0;
}

/* The caller holds transaction_lock: this creates one atomic booking action. */
static BookingResult process_booking_locked(BookingSystem *system,
                                            BookingRequest request) {
    BookingResult result = {
        .request_id = request.id,
        .train_id = request.train_id,
        .status = REQUEST_REJECTED,
    };
    int selected_berths[MAX_REQUEST_BERTHS];
    int selected_count = 0;
    int preferred_start;
    int train_slot;

    if (request.id == 0 || request.train_id < 1 || request.train_id > 99999 ||
        request.berth_count < 1 || request.berth_count > MAX_REQUEST_BERTHS) {
        strcpy(result.reason, "invalid request");
        return result;
    }
    if (request_id_seen_or_add(system, request.id)) {
        strcpy(result.reason, "duplicate request ID");
        return result;
    }
    train_slot = find_train_slot(system, request.train_id, 1);
    if (train_slot < 0) {
        strcpy(result.reason, "train inventory limit");
        return result;
    }

    preferred_start =
        request.preferred_berth >= 0 && request.preferred_berth < MAX_BERTHS
            ? request.preferred_berth
            : 0;

    /* Search from the preferred berth, then wrap around once. */
    for (int pass = 0; pass < 2 && selected_count < request.berth_count;
         pass++) {
        int first_berth = pass == 0 ? preferred_start : 0;
        int end_berth = pass == 0 ? MAX_BERTHS : preferred_start;
        for (int berth = first_berth;
             berth < end_berth && selected_count < request.berth_count;
             berth++) {
            Berth *candidate = &system->berths[train_slot][berth];
            pthread_rwlock_wrlock(&candidate->lock);
            if (candidate->reserved_by == 0) {
                /* Keep the lock until the whole set is available. */
                selected_berths[selected_count++] = berth;
            } else {
                pthread_rwlock_unlock(&candidate->lock);
            }
        }
    }

    if (selected_count != request.berth_count) {
        for (int index = 0; index < selected_count; index++) {
            pthread_rwlock_unlock(
                &system->berths[train_slot][selected_berths[index]].lock);
        }
        strcpy(result.reason, "berths unavailable");
        return result;
    }

    for (int index = 0; index < selected_count; index++) {
        int berth = selected_berths[index];
        system->berths[train_slot][berth].reserved_by = request.id;
        result.berth_ids[index] = berth;
        pthread_rwlock_unlock(&system->berths[train_slot][berth].lock);
    }
    result.berth_count = selected_count;
    result.status = REQUEST_CONFIRMED;
    strcpy(result.reason, "confirmed");
    return result;
}

/* Free only berths that are still owned by this booking. */
static void rollback_booking_locked(BookingSystem *system,
                                    const BookingResult *result) {
    int train_slot = find_train_slot(system, result->train_id, 0);
    if (train_slot < 0) {
        return;
    }
    for (int index = 0; index < result->berth_count; index++) {
        int berth = result->berth_ids[index];
        if (berth < 0 || berth >= MAX_BERTHS) {
            continue;
        }
        pthread_rwlock_wrlock(&system->berths[train_slot][berth].lock);
        if (system->berths[train_slot][berth].reserved_by ==
            result->request_id) {
            system->berths[train_slot][berth].reserved_by = 0;
        }
        pthread_rwlock_unlock(&system->berths[train_slot][berth].lock);
    }
}

BookingResult booking_process(BookingSystem *system, BookingRequest request) {
    BookingResult result;
    pthread_mutex_lock(&system->transaction_lock);
    result = process_booking_locked(system, request);
    pthread_mutex_unlock(&system->transaction_lock);
    return result;
}

BookingResult booking_commit(BookingSystem *system, Wal *wal,
                             BookingRequest request) {
    BookingResult result;
    pthread_mutex_lock(&system->transaction_lock);
    result = process_booking_locked(system, request);

    /* A ticket is confirmed only after WAL persistence succeeds. */
    if (result.status == REQUEST_CONFIRMED && wal_append(wal, &result) != 0) {
        rollback_booking_locked(system, &result);
        result.status = REQUEST_REJECTED;
        strcpy(result.reason, "persistence failure");
    }
    pthread_mutex_unlock(&system->transaction_lock);
    return result;
}

BookingResult booking_cancel(BookingSystem *system, Wal *wal, uint64_t id) {
    BookingResult result = {.request_id = id, .status = REQUEST_REJECTED};

    if (id == 0) {
        strcpy(result.reason, "invalid request ID");
        return result;
    }
    pthread_mutex_lock(&system->transaction_lock);
    for (int train = 0; train < MAX_TRAINS; train++) {
        if (system->train_ids[train] == 0) {
            continue;
        }
        result.train_id = system->train_ids[train];
        result.berth_count = 0;
        for (int berth = 0; berth < MAX_BERTHS; berth++) {
            pthread_rwlock_rdlock(&system->berths[train][berth].lock);
            if (system->berths[train][berth].reserved_by == id &&
                result.berth_count < MAX_REQUEST_BERTHS) {
                result.berth_ids[result.berth_count++] = berth;
            }
            pthread_rwlock_unlock(&system->berths[train][berth].lock);
        }
        if (result.berth_count > 0) {
            break;
        }
    }
    if (result.berth_count == 0) {
        strcpy(result.reason, "booking not found");
        pthread_mutex_unlock(&system->transaction_lock);
        return result;
    }

    /* Write cancellation before making seats available again. */
    result.status = REQUEST_CANCELLED;
    strcpy(result.reason, "cancelled");
    if (wal_append(wal, &result) != 0) {
        result.status = REQUEST_REJECTED;
        strcpy(result.reason, "persistence failure");
        pthread_mutex_unlock(&system->transaction_lock);
        return result;
    }
    rollback_booking_locked(system, &result);
    pthread_mutex_unlock(&system->transaction_lock);
    return result;
}

void booking_rollback(BookingSystem *system, const BookingResult *result) {
    if (result->status != REQUEST_CONFIRMED) {
        return;
    }
    pthread_mutex_lock(&system->transaction_lock);
    rollback_booking_locked(system, result);
    pthread_mutex_unlock(&system->transaction_lock);
}

int booking_query_status(BookingSystem *system, uint64_t id,
                         BookingResult *out) {
    int train_ids[MAX_TRAINS];

    memset(out, 0, sizeof(*out));
    out->request_id = id;
    out->status = REQUEST_REJECTED;
    if (id == 0) {
        strcpy(out->reason, "invalid request ID");
        return -1;
    }

    pthread_mutex_lock(&system->train_lock);
    memcpy(train_ids, system->train_ids, sizeof(train_ids));
    pthread_mutex_unlock(&system->train_lock);
    for (int train = 0; train < MAX_TRAINS; train++) {
        if (train_ids[train] == 0) {
            continue;
        }
        for (int berth = 0; berth < MAX_BERTHS; berth++) {
            pthread_rwlock_rdlock(&system->berths[train][berth].lock);
            if (system->berths[train][berth].reserved_by == id) {
                out->train_id = train_ids[train];
                out->status = REQUEST_CONFIRMED;
                if (out->berth_count < MAX_REQUEST_BERTHS) {
                    out->berth_ids[out->berth_count++] = berth;
                }
                strcpy(out->reason, "confirmed");
            }
            pthread_rwlock_unlock(&system->berths[train][berth].lock);
        }
    }
    if (out->status != REQUEST_CONFIRMED) {
        strcpy(out->reason, "not found or rejected");
        return -1;
    }
    return 0;
}

void booking_list_confirmed(BookingSystem *system, FILE *out) {
    int train_ids[MAX_TRAINS];

    pthread_mutex_lock(&system->train_lock);
    memcpy(train_ids, system->train_ids, sizeof(train_ids));
    pthread_mutex_unlock(&system->train_lock);
    fprintf(out, "--- Confirmed Bookings ---\n");
    for (int train = 0; train < MAX_TRAINS; train++) {
        if (train_ids[train] == 0) {
            continue;
        }
        for (int berth = 0; berth < MAX_BERTHS; berth++) {
            pthread_rwlock_rdlock(&system->berths[train][berth].lock);
            if (system->berths[train][berth].reserved_by != 0) {
                fprintf(out, "Train %d berth %d: Request %llu\n",
                        train_ids[train], berth,
                        (unsigned long long)system->berths[train][berth]
                            .reserved_by);
            }
            pthread_rwlock_unlock(&system->berths[train][berth].lock);
        }
    }
}

void booking_print_availability(BookingSystem *system, int train_id,
                                FILE *out) {
    int train_slot = find_train_slot(system, train_id, 1);
    int free_count = 0;
    int used_count = 0;

    if (train_slot < 0) {
        fprintf(out, "Availability: invalid or unavailable train %d\n",
                train_id);
        return;
    }
    fprintf(out, "Availability train=%d (3 coaches, %d berths each)\n",
            train_id, COACH_BERTHS);
    for (int coach = 0; coach < MAX_BERTHS / COACH_BERTHS; coach++) {
        int free_in_coach = 0;
        int first_berth = coach * COACH_BERTHS;
        int end_berth = first_berth + COACH_BERTHS;
        for (int berth = first_berth; berth < end_berth; berth++) {
            pthread_rwlock_rdlock(&system->berths[train_slot][berth].lock);
            if (system->berths[train_slot][berth].reserved_by != 0) {
                used_count++;
            } else {
                free_count++;
                free_in_coach++;
            }
            pthread_rwlock_unlock(&system->berths[train_slot][berth].lock);
        }
        fprintf(out, "  Coach %d: free=%d occupied=%d\n", coach + 1,
                free_in_coach, COACH_BERTHS - free_in_coach);
    }
    fprintf(out, "Total: free=%d occupied=%d capacity=%d\n", free_count,
            used_count, MAX_BERTHS);
}

int booking_available_count(BookingSystem *system, int train_id) {
    int train_slot = find_train_slot(system, train_id, 1);
    int free_count = 0;

    if (train_slot < 0) {
        return 0;
    }
    for (int berth = 0; berth < MAX_BERTHS; berth++) {
        pthread_rwlock_rdlock(&system->berths[train_slot][berth].lock);
        if (system->berths[train_slot][berth].reserved_by == 0) {
            free_count++;
        }
        pthread_rwlock_unlock(&system->berths[train_slot][berth].lock);
    }
    return free_count;
}
