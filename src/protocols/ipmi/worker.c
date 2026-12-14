/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include "chassis.h"
#include "control.h"
#include "settings.h"
#include "worker.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/string.h>
#include <guacamole/thread.h>
#include <guacamole/user.h>

#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

/**
 * The size of the buffer receiving the human-readable chassis status summary,
 * in bytes.
 */
#define GUAC_IPMI_WORKER_STATUS_LENGTH 128

/**
 * The outcome of a job performed by the worker.
 */
typedef struct guac_ipmi_job_outcome {

    /**
     * Zero if the operation succeeded, GUAC_IPMI_CHASSIS_CANCELLED if a System
     * Event Log read was stopped early, or another non-zero value on failure.
     * Not used by GUAC_IPMI_JOB_STATUS, GUAC_IPMI_JOB_POLL and
     * GUAC_IPMI_JOB_CONNECT_ACTIONS, whose outcome is the power state alone.
     */
    int status;

    /**
     * Whether a power state was read (GUAC_IPMI_JOB_STATUS,
     * GUAC_IPMI_JOB_POLL, and GUAC_IPMI_JOB_CONNECT_ACTIONS unless it applied
     * a power action).
     */
    bool power_read;

    /**
     * The chassis power state read, if power_read is true.
     */
    guac_ipmi_power_state power;

    /**
     * The power action which succeeded and whose effect should now be
     * followed (a successful GUAC_IPMI_JOB_POWER, or
     * GUAC_IPMI_JOB_CONNECT_ACTIONS which applied a power action), or
     * GUAC_IPMI_POWER_NONE.
     */
    guac_ipmi_power_action settle_action;

    /**
     * What is announced to every user about the power state, decided by
     * guac_ipmi_schedule_update() once the job has been performed.
     */
    guac_ipmi_power_report report;

    /**
     * Whether a power action is still being followed once the job has been
     * performed.
     */
    bool settling;

    /**
     * The System Event Log text read by a successful GUAC_IPMI_JOB_SEL, or
     * NULL. Ownership passes to the download once it starts.
     */
    char* sel_text;

    /**
     * The length of sel_text, in bytes.
     */
    int sel_length;

    /**
     * The number of entries in sel_text.
     */
    int sel_entries;

} guac_ipmi_job_outcome;

/**
 * A result being delivered to the users of the client.
 */
typedef struct guac_ipmi_job_delivery {

    /**
     * The job which was performed.
     */
    const guac_ipmi_job* job;

    /**
     * The outcome of the job.
     */
    guac_ipmi_job_outcome* outcome;

    /**
     * The hostname of the BMC, used to name System Event Log downloads.
     */
    const char* hostname;

    /**
     * Whether the result has been delivered to the requester yet.
     */
    bool delivered;

} guac_ipmi_job_delivery;

guac_ipmi_submit_result guac_ipmi_worker_slot_submit(
        guac_ipmi_worker_slot* slot, const guac_ipmi_job* job) {

    if (slot->state == GUAC_IPMI_WORKER_STOPPED)
        return GUAC_IPMI_SUBMIT_STOPPED;

    if (slot->state != GUAC_IPMI_WORKER_READY)
        return GUAC_IPMI_SUBMIT_NOT_READY;

    if (slot->pending.type != GUAC_IPMI_JOB_NONE)
        return GUAC_IPMI_SUBMIT_BUSY;

    /* A power action must not wait for a System Event Log read, which may
     * take a long time: ask the read to stop and run the action next */
    if (slot->running == GUAC_IPMI_JOB_SEL
            && job->type == GUAC_IPMI_JOB_POWER) {
        slot->cancel_running = true;
        slot->pending = *job;
        return GUAC_IPMI_SUBMIT_OK;
    }

    if (slot->running != GUAC_IPMI_JOB_NONE)
        return GUAC_IPMI_SUBMIT_BUSY;

    slot->pending = *job;
    return GUAC_IPMI_SUBMIT_OK;

}

bool guac_ipmi_worker_slot_take(guac_ipmi_worker_slot* slot,
        guac_ipmi_job* job) {

    if (slot->state == GUAC_IPMI_WORKER_STOPPED
            || slot->pending.type == GUAC_IPMI_JOB_NONE)
        return false;

    *job = slot->pending;
    slot->pending.type = GUAC_IPMI_JOB_NONE;
    slot->running = job->type;
    slot->cancel_running = false;
    return true;

}

guac_ipmi_power_state guac_ipmi_settle_expected_state(
        guac_ipmi_power_action action) {

    switch (action) {

        case GUAC_IPMI_POWER_ON:
        case GUAC_IPMI_POWER_CYCLE:
        case GUAC_IPMI_POWER_RESET:
            return GUAC_IPMI_POWER_STATE_ON;

        case GUAC_IPMI_POWER_OFF:
        case GUAC_IPMI_POWER_SOFT_SHUTDOWN:
            return GUAC_IPMI_POWER_STATE_OFF;

        default:
            return GUAC_IPMI_POWER_STATE_UNKNOWN;

    }

}

bool guac_ipmi_settle_reached(guac_ipmi_power_action action,
        guac_ipmi_power_state power, bool seen_off) {

    /* An "on" read before the power has dropped comes from before the cycle
     * took effect */
    if (action == GUAC_IPMI_POWER_CYCLE)
        return power == GUAC_IPMI_POWER_STATE_ON && seen_off;

    guac_ipmi_power_state expected = guac_ipmi_settle_expected_state(action);
    return expected == GUAC_IPMI_POWER_STATE_UNKNOWN || power == expected;

}

int guac_ipmi_settle_window(guac_ipmi_power_action action) {

    switch (action) {

        case GUAC_IPMI_POWER_SOFT_SHUTDOWN:
            return GUAC_IPMI_SETTLE_SOFT_SHUTDOWN_WINDOW;

        case GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT:
            return GUAC_IPMI_SETTLE_DIAGNOSTIC_DELAY;

        default:
            return GUAC_IPMI_SETTLE_WINDOW;

    }

}

int guac_ipmi_settle_first_delay(guac_ipmi_power_action action) {

    if (action == GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT)
        return GUAC_IPMI_SETTLE_DIAGNOSTIC_DELAY;

    return GUAC_IPMI_SETTLE_FIRST_DELAY;

}

int guac_ipmi_settle_next_delay(int delay) {

    if (delay >= GUAC_IPMI_SETTLE_MAX_DELAY / 2)
        return GUAC_IPMI_SETTLE_MAX_DELAY;

    return delay * 2;

}

/**
 * Returns the given CLOCK_MONOTONIC time advanced by the given number of
 * seconds.
 *
 * @param time
 *     The time to advance.
 *
 * @param seconds
 *     The number of seconds to add.
 *
 * @return
 *     The advanced time.
 */
static struct timespec guac_ipmi_worker_after(struct timespec time,
        int seconds) {
    time.tv_sec += seconds;
    return time;
}

/**
 * Returns whether the first of the given times is earlier than the second.
 *
 * @param a
 *     The first time.
 *
 * @param b
 *     The second time.
 *
 * @return
 *     true if a is earlier than b, false otherwise.
 */
static bool guac_ipmi_worker_before(const struct timespec* a,
        const struct timespec* b) {
    return a->tv_sec < b->tv_sec
        || (a->tv_sec == b->tv_sec && a->tv_nsec < b->tv_nsec);
}

void guac_ipmi_schedule_init(guac_ipmi_schedule* schedule,
        int status_interval, const struct timespec* now) {

    memset(schedule, 0, sizeof(*schedule));
    schedule->status_interval = status_interval;
    schedule->poll_delay = status_interval;
    schedule->next_poll = guac_ipmi_worker_after(*now, status_interval);
    schedule->settle_action = GUAC_IPMI_POWER_NONE;

}

bool guac_ipmi_schedule_due(const guac_ipmi_schedule* schedule,
        struct timespec* due) {

    if (schedule->settle_action != GUAC_IPMI_POWER_NONE) {
        *due = schedule->settle_next;
        return true;
    }

    if (schedule->status_interval > 0) {
        *due = schedule->next_poll;
        return true;
    }

    return false;

}

guac_ipmi_power_report guac_ipmi_schedule_update(guac_ipmi_schedule* schedule,
        const struct timespec* now, guac_ipmi_power_action action,
        bool power_read, guac_ipmi_power_state power) {

    /* A new power action replaces any action being followed */
    if (action != GUAC_IPMI_POWER_NONE) {
        schedule->settle_action = action;
        schedule->settle_seen_off = false;
        schedule->settle_deadline = guac_ipmi_worker_after(*now,
                guac_ipmi_settle_window(action));
        schedule->settle_delay = guac_ipmi_settle_first_delay(action);
        schedule->settle_next = guac_ipmi_worker_after(*now,
                schedule->settle_delay);
        return GUAC_IPMI_POWER_REPORT_PENDING;
    }

    if (!power_read)
        return GUAC_IPMI_POWER_REPORT_NONE;

    /* Periodic reads back off while the BMC does not answer, so that a dead
     * BMC is not kept busy (and teardown rarely finds a read in progress) */
    if (power == GUAC_IPMI_POWER_STATE_UNKNOWN) {
        int limit = GUAC_IPMI_MAX_POLL_DELAY;
        if (schedule->status_interval > limit)
            limit = schedule->status_interval;
        schedule->poll_delay = schedule->poll_delay > limit / 2
                ? limit : schedule->poll_delay * 2;
    }
    else
        schedule->poll_delay = schedule->status_interval;

    schedule->next_poll = guac_ipmi_worker_after(*now, schedule->poll_delay);

    action = schedule->settle_action;
    if (action == GUAC_IPMI_POWER_NONE)
        return GUAC_IPMI_POWER_REPORT_STATE;

    if (power == GUAC_IPMI_POWER_STATE_OFF)
        schedule->settle_seen_off = true;

    /* Announce what was read once the action has settled */
    if (guac_ipmi_settle_reached(action, power, schedule->settle_seen_off)) {
        schedule->settle_action = GUAC_IPMI_POWER_NONE;
        return GUAC_IPMI_POWER_REPORT_STATE;
    }

    /* Once the time allowed has run out, the state read may still be one the
     * chassis is passing through, so it is not announced; periodic reads
     * fill in the real state */
    if (!guac_ipmi_worker_before(now, &schedule->settle_deadline)) {
        schedule->settle_action = GUAC_IPMI_POWER_NONE;
        return GUAC_IPMI_POWER_REPORT_UNCONFIRMED;
    }

    /* Read again later, no later than the deadline, so that the last read
     * happens when the time allowed runs out */
    schedule->settle_delay = guac_ipmi_settle_next_delay(
            schedule->settle_delay);
    schedule->settle_next = guac_ipmi_worker_after(*now,
            schedule->settle_delay);
    if (guac_ipmi_worker_before(&schedule->settle_deadline,
                &schedule->settle_next))
        schedule->settle_next = schedule->settle_deadline;

    return power != GUAC_IPMI_POWER_STATE_UNKNOWN
        ? GUAC_IPMI_POWER_REPORT_CHECKED : GUAC_IPMI_POWER_REPORT_NONE;

}

void guac_ipmi_job_set_requester(guac_ipmi_job* job, guac_user* user) {

    guac_strlcpy(job->requester_id,
            user->user_id != NULL ? user->user_id : "",
            sizeof(job->requester_id));

    guac_strlcpy(job->requester_name,
            user->info.name != NULL ? user->info.name : "",
            sizeof(job->requester_name));

}

/**
 * guac_ipmi_chassis_log_handler which logs on behalf of the worker's client,
 * dropping every message once the worker has been stopped (the client may be
 * freed at any point after that).
 *
 * @param data
 *     The guac_ipmi_worker.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     A printf-style format string.
 *
 * @param args
 *     The arguments of the format string.
 */
static void guac_ipmi_worker_log(void* data, guac_client_log_level level,
        const char* format, va_list args) {

    guac_ipmi_worker* worker = (guac_ipmi_worker*) data;

    pthread_mutex_lock(&worker->lock);
    if (worker->slot.state != GUAC_IPMI_WORKER_STOPPED)
        vguac_client_log(worker->client, level, format, args);
    pthread_mutex_unlock(&worker->lock);

}

/**
 * Logs a message through guac_ipmi_worker_log().
 *
 * @param worker
 *     The worker logging the message.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     A printf-style format string.
 *
 * @param ...
 *     The arguments of the format string.
 */
static void guac_ipmi_worker_logf(guac_ipmi_worker* worker,
        guac_client_log_level level, const char* format, ...) {

    va_list args;
    va_start(args, format);
    guac_ipmi_worker_log(worker, level, format, args);
    va_end(args);

}

/**
 * guac_ipmi_chassis_cancel_check which reports whether the running System
 * Event Log read should stop: either a power action asked it to, or the
 * worker was stopped.
 *
 * @param data
 *     The guac_ipmi_worker.
 *
 * @return
 *     Non-zero if the read should stop, zero otherwise.
 */
static int guac_ipmi_worker_sel_cancelled(void* data) {

    guac_ipmi_worker* worker = (guac_ipmi_worker*) data;

    pthread_mutex_lock(&worker->lock);
    int cancelled = worker->slot.cancel_running
            || worker->slot.state == GUAC_IPMI_WORKER_STOPPED;
    pthread_mutex_unlock(&worker->lock);

    return cancelled;

}

/**
 * Returns a short name for the given job type, for logging.
 *
 * @param type
 *     The job type.
 *
 * @return
 *     A static, human-readable name for the job type.
 */
static const char* guac_ipmi_job_name(guac_ipmi_job_type type) {

    switch (type) {

        case GUAC_IPMI_JOB_POWER:
            return "power";

        case GUAC_IPMI_JOB_STATUS:
            return "status";

        case GUAC_IPMI_JOB_IDENTIFY:
            return "identify";

        case GUAC_IPMI_JOB_SEL:
            return "sel";

        case GUAC_IPMI_JOB_BOOT:
            return "boot";

        case GUAC_IPMI_JOB_CONNECT_ACTIONS:
            return "connect-actions";

        case GUAC_IPMI_JOB_POLL:
            return "poll";

        default:
            return "none";

    }

}

/**
 * Performs the given job against the BMC. This may block for as long as the
 * chassis session timeouts allow, and touches neither the client nor its
 * users.
 *
 * @param worker
 *     The worker performing the job.
 *
 * @param job
 *     The job to perform.
 *
 * @param outcome
 *     The structure receiving the outcome of the job.
 */
static void guac_ipmi_worker_run(guac_ipmi_worker* worker,
        const guac_ipmi_job* job, guac_ipmi_job_outcome* outcome) {

    const guac_ipmi_chassis_config* config = &worker->config;
    char status[GUAC_IPMI_WORKER_STATUS_LENGTH];

    outcome->status = 1;
    outcome->power_read = false;
    outcome->power = GUAC_IPMI_POWER_STATE_UNKNOWN;
    outcome->settle_action = GUAC_IPMI_POWER_NONE;
    outcome->report = GUAC_IPMI_POWER_REPORT_NONE;
    outcome->settling = false;
    outcome->sel_text = NULL;
    outcome->sel_length = 0;
    outcome->sel_entries = 0;

    /* The periodic reads would flood the log */
    if (job->type != GUAC_IPMI_JOB_POLL)
        guac_ipmi_worker_logf(worker, GUAC_LOG_DEBUG, "Running chassis job "
                "\"%s\" requested by \"%s\".",
                guac_ipmi_job_name(job->type), job->requester_name);

    switch (job->type) {

        /* The effect of a successful action is followed by later reads, as
         * the chassis may take a while to reach its new state */
        case GUAC_IPMI_JOB_POWER:
            outcome->status = guac_ipmi_chassis_power(config, job->action);
            if (outcome->status == 0)
                outcome->settle_action = job->action;
            break;

        case GUAC_IPMI_JOB_STATUS:
        case GUAC_IPMI_JOB_POLL:
            outcome->power = guac_ipmi_chassis_status(config, status,
                    sizeof(status));
            outcome->power_read = true;
            break;

        case GUAC_IPMI_JOB_IDENTIFY:
            outcome->status = guac_ipmi_chassis_identify(config,
                    job->identify_interval);
            break;

        case GUAC_IPMI_JOB_SEL:
            outcome->status = guac_ipmi_chassis_sel(config,
                    job->sel_max_entries, &outcome->sel_text,
                    &outcome->sel_length, &outcome->sel_entries,
                    guac_ipmi_worker_sel_cancelled, worker);
            break;

        case GUAC_IPMI_JOB_BOOT:
            outcome->status = guac_ipmi_chassis_set_boot_device(config,
                    job->boot, job->boot_persistent);
            break;

        case GUAC_IPMI_JOB_CONNECT_ACTIONS:

            /* Apply any boot device override prior to powering the system
             * on */
            if (job->boot != GUAC_IPMI_BOOT_NONE
                    && guac_ipmi_chassis_set_boot_device(config, job->boot,
                        job->boot_persistent) == 0)
                guac_ipmi_worker_logf(worker, GUAC_LOG_INFO,
                        "Applied boot device override.");

            /* Perform any requested power action, whose effect is then
             * followed like that of any other power action */
            if (job->action != GUAC_IPMI_POWER_NONE
                    && guac_ipmi_chassis_power(config, job->action) == 0) {
                guac_ipmi_worker_logf(worker, GUAC_LOG_INFO,
                        "Applied power-on-connect action.");
                outcome->settle_action = job->action;
                break;
            }

            /* Otherwise give every user an authoritative power state now */
            outcome->power = guac_ipmi_chassis_status(config, status,
                    sizeof(status));
            outcome->power_read = true;
            break;

        default:
            break;

    }

}

/**
 * Logs, at the INFO level, which user requested the given job and how it
 * ended. The requester's name was copied into the job when it was submitted,
 * as the user may have left since.
 *
 * @param worker
 *     The worker which performed the job.
 *
 * @param job
 *     The job which was performed.
 *
 * @param outcome
 *     The outcome of the job.
 */
static void guac_ipmi_worker_log_outcome(guac_ipmi_worker* worker,
        const guac_ipmi_job* job, const guac_ipmi_job_outcome* outcome) {

    bool ok = (outcome->status == 0);
    const char* action;

    switch (job->type) {

        case GUAC_IPMI_JOB_POWER:
            action = guac_ipmi_control_power_action_name(job->action);
            break;

        case GUAC_IPMI_JOB_STATUS:
            action = "refresh-status";
            ok = (outcome->power != GUAC_IPMI_POWER_STATE_UNKNOWN);
            break;

        case GUAC_IPMI_JOB_IDENTIFY:
            action = "identify";
            break;

        case GUAC_IPMI_JOB_SEL:
            action = "read-sel";
            break;

        case GUAC_IPMI_JOB_BOOT:
            action = job->boot == GUAC_IPMI_BOOT_NONE
                    ? "clearing the boot device override"
                    : "a boot device override";
            break;

        /* Either a power action was applied, or the power state was read */
        case GUAC_IPMI_JOB_CONNECT_ACTIONS:
            action = "connect-time actions";
            ok = (outcome->settle_action != GUAC_IPMI_POWER_NONE
                    || outcome->power != GUAC_IPMI_POWER_STATE_UNKNOWN);
            break;

        default:
            return;

    }

    const char* result = ok ? "succeeded" : "failed";
    if (job->type == GUAC_IPMI_JOB_SEL
            && outcome->status == GUAC_IPMI_CHASSIS_CANCELLED)
        result = "cancelled";

    const char* name = job->requester_name[0] != '\0'
            ? job->requester_name : job->requester_id;

    guac_ipmi_worker_logf(worker, GUAC_LOG_INFO, "User \"%s\" requested "
            "%s: %s.", name, action, result);

}

/**
 * Writes the "result" line of a job, and starts any System Event Log
 * download, for the user which requested it.
 *
 * @param user
 *     The user which requested the job.
 *
 * @param delivery
 *     The result being delivered.
 */
static void guac_ipmi_worker_send(guac_user* user,
        guac_ipmi_job_delivery* delivery) {

    const guac_ipmi_job* job = delivery->job;
    guac_ipmi_job_outcome* outcome = delivery->outcome;
    bool ok = (outcome->status == 0);
    guac_ipmi_result_status status =
        ok ? GUAC_IPMI_RESULT_OK : GUAC_IPMI_RESULT_ERROR;

    switch (job->type) {

        case GUAC_IPMI_JOB_POWER:
            guac_ipmi_status_send_result(user, job->request_id, status,
                    ok ? "Command sent." : "Command failed.");
            break;

        /* While a power action settles, the state read may be one the
         * chassis is only passing through */
        case GUAC_IPMI_JOB_STATUS:
            if (outcome->power == GUAC_IPMI_POWER_STATE_UNKNOWN)
                guac_ipmi_status_send_result(user, job->request_id,
                        GUAC_IPMI_RESULT_ERROR,
                        "Unable to read the power state.");
            else if (outcome->settling)
                guac_ipmi_status_send_result(user, job->request_id,
                        GUAC_IPMI_RESULT_OK, "Power action in progress.");
            else
                guac_ipmi_status_send_result(user, job->request_id,
                        GUAC_IPMI_RESULT_OK,
                        outcome->power == GUAC_IPMI_POWER_STATE_ON
                            ? "Power is on." : "Power is off.");
            break;

        /* An interval of zero turns the LED off */
        case GUAC_IPMI_JOB_IDENTIFY:
            if (job->identify_interval == 0)
                guac_ipmi_status_send_result(user, job->request_id, status,
                        ok ? "Identify LED turned off."
                           : "Unable to turn off identify LED.");
            else
                guac_ipmi_status_send_result(user, job->request_id, status,
                        ok ? "Identify LED activated."
                           : "Unable to activate identify LED.");
            break;

        /* The download takes ownership of the text */
        case GUAC_IPMI_JOB_SEL:
            if (outcome->status == GUAC_IPMI_CHASSIS_CANCELLED)
                guac_ipmi_status_send_result(user, job->request_id,
                        GUAC_IPMI_RESULT_ERROR, "Cancelled by a power action.");
            else if (!ok)
                guac_ipmi_status_send_result(user, job->request_id,
                        GUAC_IPMI_RESULT_ERROR,
                        "Unable to read System Event Log.");
            else {
                guac_ipmi_control_start_sel_download(user, job->request_id,
                        delivery->hostname, outcome->sel_text,
                        outcome->sel_length, outcome->sel_entries);
                outcome->sel_text = NULL;
            }
            break;

        default:
            break;

    }

}

/**
 * Callback for guac_client_foreach_user() and
 * guac_client_foreach_pending_user() which writes a result to the user that
 * requested the job. The user is identified by its user_id rather than by
 * address, as a freed guac_user may be reallocated for a new user.
 *
 * @param user
 *     The user being visited.
 *
 * @param data
 *     The guac_ipmi_job_delivery.
 *
 * @return
 *     Always NULL.
 */
static void* guac_ipmi_worker_send_to_requester(guac_user* user,
        void* data) {

    guac_ipmi_job_delivery* delivery = (guac_ipmi_job_delivery*) data;

    if (!delivery->delivered && user->user_id != NULL
            && strcmp(user->user_id, delivery->job->requester_id) == 0) {
        guac_ipmi_worker_send(user, delivery);
        delivery->delivered = true;
    }

    return NULL;

}

/**
 * Delivers the result of a job: what it tells about the power state
 * (outcome->report), and the result of a boot device override, go to every
 * user and pending user, and any other
 * "result" line (plus any download) to the user which requested the job, if
 * still present. Must be called with the worker's delivering flag set and its
 * lock released, so that slow users never delay submissions.
 *
 * @param worker
 *     The worker delivering the result.
 *
 * @param job
 *     The job which was performed.
 *
 * @param outcome
 *     The outcome of the job.
 */
static void guac_ipmi_worker_deliver(guac_ipmi_worker* worker,
        const guac_ipmi_job* job, guac_ipmi_job_outcome* outcome) {

    guac_ipmi_job_delivery delivery = {
        .job = job,
        .outcome = outcome,
        .hostname = worker->config.hostname,
        .delivered = false
    };

    guac_client* client = worker->client;

    switch (outcome->report) {

        case GUAC_IPMI_POWER_REPORT_PENDING:
            guac_ipmi_status_set_power_pending(client,
                    outcome->settle_action);
            break;

        case GUAC_IPMI_POWER_REPORT_STATE:
            guac_ipmi_status_set_power(client, outcome->power);
            break;

        case GUAC_IPMI_POWER_REPORT_CHECKED:
            guac_ipmi_status_set_checked(client);
            break;

        case GUAC_IPMI_POWER_REPORT_UNCONFIRMED:
            guac_ipmi_status_set_power(client, GUAC_IPMI_POWER_STATE_UNKNOWN);
            guac_ipmi_status_broadcast_result(client, NULL,
                    GUAC_IPMI_RESULT_ERROR, "Power action not confirmed.");
            break;

        default:
            break;

    }

    /* A boot device override is set through argv, which has no request id,
     * so its result goes to everyone, with the id reserved for it */
    if (job->type == GUAC_IPMI_JOB_BOOT) {
        bool ok = (outcome->status == 0);
        const char* text;
        if (job->boot == GUAC_IPMI_BOOT_NONE)
            text = ok ? "Boot device override cleared."
                      : "Unable to clear boot device override.";
        else
            text = ok ? "Boot device override applied."
                      : "Unable to apply boot device override.";
        guac_ipmi_status_broadcast_result(client, GUAC_IPMI_RESULT_ID_BOOT,
                ok ? GUAC_IPMI_RESULT_OK : GUAC_IPMI_RESULT_ERROR, text);
        return;
    }

    if (job->requester_id[0] == '\0')
        return;

    /* Pending users first, so that a requester promoted between the two
     * scans is still found */
    guac_client_foreach_pending_user(client,
            guac_ipmi_worker_send_to_requester, &delivery);
    if (!delivery.delivered)
        guac_client_foreach_user(client, guac_ipmi_worker_send_to_requester,
                &delivery);

}

/**
 * Frees the strings of the given chassis configuration, scrubbing the secrets
 * first.
 *
 * @param config
 *     The configuration whose strings should be freed.
 */
static void guac_ipmi_worker_free_config(guac_ipmi_chassis_config* config) {

    guac_mem_free(config->hostname);
    guac_mem_free(config->address);
    guac_mem_free(config->username);

    if (config->password != NULL)
        explicit_bzero(config->password, strlen(config->password));
    guac_mem_free(config->password);

    if (config->k_g != NULL)
        explicit_bzero(config->k_g, config->k_g_length);
    guac_mem_free(config->k_g);

    config->k_g_length = 0;

}

/**
 * Waits for the next job: a job submitted to the slot, which always comes
 * first, or else a read of the power state the worker starts itself once it
 * is due, either while following a power action or periodically. Must be
 * called with the worker's lock held.
 *
 * @param worker
 *     The worker waiting for a job.
 *
 * @param job
 *     The job structure which receives the job to perform.
 *
 * @return
 *     true if a job was received, false if the worker was stopped.
 */
static bool guac_ipmi_worker_wait(guac_ipmi_worker* worker,
        guac_ipmi_job* job) {

    for (;;) {

        /* Nothing is taken once stopped, so a job queued during teardown
         * never starts */
        if (worker->slot.state == GUAC_IPMI_WORKER_STOPPED)
            return false;

        if (guac_ipmi_worker_slot_take(&worker->slot, job))
            return true;

        /* Find when the next read of the power state is due, if any */
        struct timespec due;
        bool scheduled = worker->slot.state == GUAC_IPMI_WORKER_READY
                && guac_ipmi_schedule_due(&worker->schedule, &due);

        if (!scheduled) {
            pthread_cond_wait(&worker->cond, &worker->lock);
            continue;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        /* The read leaves the slot idle, so that a job submitted meanwhile is
         * accepted rather than refused as busy, and runs as soon as the read
         * finishes */
        if (!guac_ipmi_worker_before(&now, &due)) {
            memset(job, 0, sizeof(*job));
            job->type = GUAC_IPMI_JOB_POLL;
            worker->polling = true;
            return true;
        }

        pthread_cond_timedwait(&worker->cond, &worker->lock, &due);

    }

}

/**
 * Updates the worker's schedule of power state reads after the given job,
 * deciding what the job tells every user about the power state
 * (outcome->report) and whether a power action is still being followed
 * (outcome->settling). Must be called with the worker's lock held.
 *
 * @param worker
 *     The worker which performed the job.
 *
 * @param outcome
 *     The outcome of the job.
 */
static void guac_ipmi_worker_track(guac_ipmi_worker* worker,
        guac_ipmi_job_outcome* outcome) {

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    outcome->report = guac_ipmi_schedule_update(&worker->schedule, &now,
            outcome->settle_action, outcome->power_read, outcome->power);
    outcome->settling =
        (worker->schedule.settle_action != GUAC_IPMI_POWER_NONE);

}

/**
 * The worker thread: waits for a job, performs it, delivers its result, and
 * repeats until the worker is stopped.
 *
 * @param data
 *     The guac_ipmi_worker.
 *
 * @return
 *     Always NULL.
 */
static void* guac_ipmi_worker_thread(void* data) {

    guac_ipmi_worker* worker = (guac_ipmi_worker*) data;

    pthread_mutex_lock(&worker->lock);

    guac_ipmi_job job;
    while (guac_ipmi_worker_wait(worker, &job)) {

        pthread_mutex_unlock(&worker->lock);

        guac_ipmi_job_outcome outcome;
        guac_ipmi_worker_run(worker, &job, &outcome);
        guac_ipmi_worker_log_outcome(worker, &job, &outcome);

        /* Deliver the result unless the worker was stopped meanwhile, without
         * holding the lock across socket writes */
        pthread_mutex_lock(&worker->lock);
        guac_ipmi_worker_track(worker, &outcome);
        if (worker->slot.state != GUAC_IPMI_WORKER_STOPPED) {

            worker->delivering = true;
            pthread_mutex_unlock(&worker->lock);

            guac_ipmi_worker_deliver(worker, &job, &outcome);

            pthread_mutex_lock(&worker->lock);
            worker->delivering = false;
            pthread_cond_broadcast(&worker->cond);

        }

        worker->slot.running = GUAC_IPMI_JOB_NONE;
        worker->polling = false;
        guac_mem_free(outcome.sel_text);

    }

    pthread_mutex_unlock(&worker->lock);

    guac_ipmi_worker_free_config(&worker->config);
    return NULL;

}

guac_ipmi_worker* guac_ipmi_worker_create(guac_client* client) {

    guac_ipmi_worker* worker = guac_mem_zalloc(sizeof(guac_ipmi_worker));

    /* Waits for the next power state read are timed against the monotonic
     * clock, so that changes to the system time do not affect them */
    pthread_condattr_t cond_attr;
    pthread_condattr_init(&cond_attr);
    pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);

    pthread_mutex_init(&worker->lock, NULL);
    pthread_cond_init(&worker->cond, &cond_attr);
    pthread_condattr_destroy(&cond_attr);

    worker->slot.state = GUAC_IPMI_WORKER_NOT_READY;
    worker->slot.pending.type = GUAC_IPMI_JOB_NONE;
    worker->slot.running = GUAC_IPMI_JOB_NONE;
    worker->schedule.settle_action = GUAC_IPMI_POWER_NONE;
    worker->client = client;

    if (guac_thread_create(&worker->thread, guac_ipmi_worker_thread,
                worker, "ipmi-chassis")) {
        pthread_cond_destroy(&worker->cond);
        pthread_mutex_destroy(&worker->lock);
        guac_mem_free(worker);
        return NULL;
    }

    return worker;

}

void guac_ipmi_worker_start(guac_ipmi_worker* worker,
        const guac_ipmi_settings* settings, const guac_ipmi_job* first_job) {

    pthread_mutex_lock(&worker->lock);

    if (worker->slot.state != GUAC_IPMI_WORKER_NOT_READY) {
        pthread_mutex_unlock(&worker->lock);
        return;
    }

    guac_ipmi_chassis_config* config = &worker->config;
    config->hostname = guac_strdup(settings->hostname);
    config->address = guac_strdup(settings->address);
    config->username = guac_strdup(settings->username);
    config->password = guac_strdup(settings->password);

    if (settings->k_g != NULL) {
        config->k_g = guac_mem_alloc(settings->k_g_length);
        memcpy(config->k_g, settings->k_g, settings->k_g_length);
        config->k_g_length = settings->k_g_length;
    }

    config->privilege_level = settings->privilege_level;
    config->cipher_suite = settings->cipher_suite;
    config->encryption_policy = settings->encryption_policy;
    config->chassis_workaround_flags = settings->chassis_workaround_flags;
    config->chassis_timeout = settings->chassis_timeout;
    config->chassis_retransmission_timeout =
        settings->chassis_retransmission_timeout;
    config->log_handler = guac_ipmi_worker_log;
    config->log_data = worker;

    /* The first periodic read comes one interval after the start, unless a
     * job reads the power state earlier */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    guac_ipmi_schedule_init(&worker->schedule, settings->status_interval,
            &now);

    if (first_job != NULL)
        worker->slot.pending = *first_job;

    worker->slot.state = GUAC_IPMI_WORKER_READY;
    pthread_cond_broadcast(&worker->cond);
    pthread_mutex_unlock(&worker->lock);

}

guac_ipmi_submit_result guac_ipmi_worker_submit(guac_ipmi_worker* worker,
        const guac_ipmi_job* job) {

    pthread_mutex_lock(&worker->lock);
    guac_ipmi_submit_result result =
        guac_ipmi_worker_slot_submit(&worker->slot, job);
    if (result == GUAC_IPMI_SUBMIT_OK)
        pthread_cond_broadcast(&worker->cond);
    pthread_mutex_unlock(&worker->lock);

    return result;

}

void guac_ipmi_worker_stop(guac_ipmi_worker* worker) {

    pthread_mutex_lock(&worker->lock);

    /* From here on, no job starts, no result is delivered, nothing is
     * logged, and a running System Event Log read stops at its next record */
    worker->slot.state = GUAC_IPMI_WORKER_STOPPED;
    pthread_cond_broadcast(&worker->cond);

    /* Every user has left, so a delivery in progress fails fast */
    while (worker->delivering)
        pthread_cond_wait(&worker->cond, &worker->lock);

    bool busy = (worker->slot.running != GUAC_IPMI_JOB_NONE
            || worker->polling);
    pthread_mutex_unlock(&worker->lock);

    /* An idle worker exits at once */
    if (!busy) {
        guac_thread_join(&worker->thread, NULL);
        pthread_cond_destroy(&worker->cond);
        pthread_mutex_destroy(&worker->lock);
        guac_mem_free(worker);
        return;
    }

    /* A worker blocked in libfreeipmi cannot be interrupted, and waiting for
     * it could exceed guacd's teardown deadline. Leave it to exit on its own
     * once its chassis session returns or times out; the worker structure is
     * leaked deliberately, as the thread still uses it, and the BMC session is
     * left to time out on the BMC. */
    guac_client_log(worker->client, GUAC_LOG_DEBUG, "Chassis operation still "
            "in progress; leaving it to finish in the background.");
    guac_thread_detach(&worker->thread);

}
