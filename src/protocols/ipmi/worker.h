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

#ifndef GUAC_IPMI_WORKER_H
#define GUAC_IPMI_WORKER_H

#include "chassis.h"
#include "settings.h"

#include <guacamole/client.h>
#include <guacamole/thread.h>
#include <guacamole/user.h>

#include <pthread.h>
#include <stdbool.h>
#include <time.h>

/**
 * The size of guac_ipmi_job.requester_id, including the null terminator.
 */
#define GUAC_IPMI_JOB_REQUESTER_ID_LENGTH 64

/**
 * The size of guac_ipmi_job.requester_name, including the null terminator.
 */
#define GUAC_IPMI_JOB_REQUESTER_NAME_LENGTH 128

/**
 * The size of guac_ipmi_job.request_id, including the null terminator. This
 * matches the longest request id accepted on the control pipe (16).
 */
#define GUAC_IPMI_JOB_REQUEST_ID_LENGTH 17

/**
 * The number of seconds a power action is followed by reads of the power
 * state before the last state read is announced, whatever it is.
 */
#define GUAC_IPMI_SETTLE_WINDOW 30

/**
 * The number of seconds a soft shutdown is followed by reads of the power
 * state. The operating system may take minutes to shut down.
 */
#define GUAC_IPMI_SETTLE_SOFT_SHUTDOWN_WINDOW 180

/**
 * The number of seconds between a diagnostic interrupt and the single read of
 * the power state that follows it.
 */
#define GUAC_IPMI_SETTLE_DIAGNOSTIC_DELAY 2

/**
 * The number of seconds between any other power action and the first read of
 * the power state that follows it. Each later read doubles the delay, up to
 * GUAC_IPMI_SETTLE_MAX_DELAY.
 */
#define GUAC_IPMI_SETTLE_FIRST_DELAY 1

/**
 * The longest delay, in seconds, between two reads of the power state
 * following a power action. This is below three times
 * GUAC_IPMI_MIN_STATUS_INTERVAL, after which clients consider the power state
 * stale.
 */
#define GUAC_IPMI_SETTLE_MAX_DELAY 8

/**
 * The longest delay, in seconds, between two periodic reads of the power
 * state while the BMC does not answer, unless the status interval itself is
 * longer. Each failed read doubles the delay, up to this value; a successful
 * read restores the status interval.
 */
#define GUAC_IPMI_MAX_POLL_DELAY 300

/**
 * The kinds of chassis operation performed by the worker.
 */
typedef enum guac_ipmi_job_type {

    /**
     * No job. Marks an empty slot or an idle worker.
     */
    GUAC_IPMI_JOB_NONE,

    /**
     * A chassis power action (guac_ipmi_job.action). If it succeeds, the
     * worker follows its effect with reads of the chassis power state, and
     * the state it settles on is broadcast to every user.
     */
    GUAC_IPMI_JOB_POWER,

    /**
     * A read of the chassis power state, which is broadcast to every user.
     */
    GUAC_IPMI_JOB_STATUS,

    /**
     * Activation of the chassis identify LED
     * (guac_ipmi_job.identify_interval).
     */
    GUAC_IPMI_JOB_IDENTIFY,

    /**
     * A read of the System Event Log (guac_ipmi_job.sel_max_entries), sent
     * to the requester as a file.
     */
    GUAC_IPMI_JOB_SEL,

    /**
     * A boot device override (guac_ipmi_job.boot and boot_persistent), set
     * through argv. Its result is sent to every user.
     */
    GUAC_IPMI_JOB_BOOT,

    /**
     * The actions performed once the SOL session is up: any configured boot
     * device override and power-on-connect action. The power state is then
     * followed as for GUAC_IPMI_JOB_POWER if a power action was applied, and
     * read once otherwise; either way it is broadcast to every user.
     */
    GUAC_IPMI_JOB_CONNECT_ACTIONS,

    /**
     * A read of the chassis power state started by the worker itself, either
     * periodically (status-interval) or while following a power action. It
     * is never submitted, and never makes the slot busy: a job submitted
     * while it runs is accepted, and starts as soon as the read finishes
     * (which may take up to the chassis timeout).
     */
    GUAC_IPMI_JOB_POLL

} guac_ipmi_job_type;

/**
 * A request for the worker to perform one chassis operation. Jobs are copied
 * by value and refer to no connection state.
 */
typedef struct guac_ipmi_job {

    /**
     * The kind of operation requested.
     */
    guac_ipmi_job_type type;

    /**
     * The maximum number of System Event Log entries to send, keeping the
     * most recent (GUAC_IPMI_JOB_SEL).
     */
    int sel_max_entries;

    /**
     * The power action to perform (GUAC_IPMI_JOB_POWER and
     * GUAC_IPMI_JOB_CONNECT_ACTIONS).
     */
    guac_ipmi_power_action action;

    /**
     * The boot device to force (GUAC_IPMI_JOB_BOOT and
     * GUAC_IPMI_JOB_CONNECT_ACTIONS).
     */
    guac_ipmi_boot_device boot;

    /**
     * Whether the boot device override persists across boots
     * (GUAC_IPMI_JOB_BOOT and GUAC_IPMI_JOB_CONNECT_ACTIONS).
     */
    bool boot_persistent;

    /**
     * The number of seconds the identify LED stays on
     * (GUAC_IPMI_JOB_IDENTIFY).
     */
    int identify_interval;

    /**
     * A copy of the user_id of the user which requested the job, or "" if no
     * user requested it. The result is delivered to the user with this ID,
     * if that user is still connected.
     */
    char requester_id[GUAC_IPMI_JOB_REQUESTER_ID_LENGTH];

    /**
     * A copy of the name of the user which requested the job, for logging, or
     * "" if unknown.
     */
    char requester_name[GUAC_IPMI_JOB_REQUESTER_NAME_LENGTH];

    /**
     * The identifier of the request, echoed back with the result, or "" if
     * none.
     */
    char request_id[GUAC_IPMI_JOB_REQUEST_ID_LENGTH];

} guac_ipmi_job;

/**
 * The lifecycle states of the worker.
 */
typedef enum guac_ipmi_worker_state {

    /**
     * The chassis configuration has not been installed yet. No job is
     * accepted.
     */
    GUAC_IPMI_WORKER_NOT_READY,

    /**
     * Jobs are accepted.
     */
    GUAC_IPMI_WORKER_READY,

    /**
     * The connection is being torn down. No job is accepted or started, and
     * no result is delivered.
     */
    GUAC_IPMI_WORKER_STOPPED

} guac_ipmi_worker_state;

/**
 * The outcome of submitting a job to the worker.
 */
typedef enum guac_ipmi_submit_result {

    /**
     * The job was accepted and will be performed.
     */
    GUAC_IPMI_SUBMIT_OK,

    /**
     * Another job is pending or running.
     */
    GUAC_IPMI_SUBMIT_BUSY,

    /**
     * The worker has not been started yet.
     */
    GUAC_IPMI_SUBMIT_NOT_READY,

    /**
     * The worker has been stopped.
     */
    GUAC_IPMI_SUBMIT_STOPPED

} guac_ipmi_submit_result;

/**
 * The scheduling state of the worker: its lifecycle state, its single job
 * slot, and the job it is running. This structure is manipulated only through
 * the guac_ipmi_worker_slot_*() functions, which perform no locking of their
 * own, so that the scheduling rules can be tested without threads.
 */
typedef struct guac_ipmi_worker_slot {

    /**
     * The lifecycle state of the worker.
     */
    guac_ipmi_worker_state state;

    /**
     * The job waiting to be run. A type of GUAC_IPMI_JOB_NONE means the slot
     * is empty.
     */
    guac_ipmi_job pending;

    /**
     * The type of the job being run, or GUAC_IPMI_JOB_NONE if the worker is
     * idle.
     */
    guac_ipmi_job_type running;

    /**
     * Whether the running job (a System Event Log read) has been asked to
     * stop early so that a power action can run.
     */
    bool cancel_running;

} guac_ipmi_worker_slot;

/**
 * What a read of the power state, or a power action, tells every user about
 * the chassis power state.
 */
typedef enum guac_ipmi_power_report {

    /**
     * Nothing.
     */
    GUAC_IPMI_POWER_REPORT_NONE,

    /**
     * A power action succeeded and its effect is now being followed
     * ("power pending").
     */
    GUAC_IPMI_POWER_REPORT_PENDING,

    /**
     * The power state read is the state to announce ("power"), as no power
     * action is being followed, or the one being followed has settled.
     */
    GUAC_IPMI_POWER_REPORT_STATE,

    /**
     * The power state was read while a power action is still being followed:
     * only the fact that a read succeeded is announced ("checked").
     */
    GUAC_IPMI_POWER_REPORT_CHECKED,

    /**
     * The time allowed for the power action being followed ran out before
     * its expected state was read: the power state is announced as unknown
     * ("power unknown"), along with a result telling every user that the
     * action was not confirmed.
     */
    GUAC_IPMI_POWER_REPORT_UNCONFIRMED

} guac_ipmi_power_report;

/**
 * The schedule of the power state reads the worker makes on its own:
 * periodic reads, and the reads following a power action. This structure is
 * manipulated only through the guac_ipmi_schedule_*() functions, which take
 * the current time as a parameter and perform no locking, so that the
 * scheduling rules can be tested without threads or clocks. All times are
 * CLOCK_MONOTONIC.
 */
typedef struct guac_ipmi_schedule {

    /**
     * The interval, in seconds, between periodic reads of the power state, or
     * zero if there are none.
     */
    int status_interval;

    /**
     * The current delay, in seconds, between periodic reads: status_interval,
     * or longer after failed reads (see GUAC_IPMI_MAX_POLL_DELAY).
     */
    int poll_delay;

    /**
     * When the next periodic read of the power state is due. Pushed back by
     * every read.
     */
    struct timespec next_poll;

    /**
     * The power action whose effect is being followed by reads of the power
     * state, or GUAC_IPMI_POWER_NONE if none is.
     */
    guac_ipmi_power_action settle_action;

    /**
     * Whether the power state has been read as off since settle_action was
     * performed.
     */
    bool settle_seen_off;

    /**
     * When following settle_action stops.
     */
    struct timespec settle_deadline;

    /**
     * When the next read following settle_action is due.
     */
    struct timespec settle_next;

    /**
     * The delay, in seconds, before the last read following settle_action.
     */
    int settle_delay;

} guac_ipmi_schedule;

/**
 * The chassis worker: a single thread performing every chassis operation of a
 * connection, one at a time, so that no user handler ever waits on the BMC.
 */
typedef struct guac_ipmi_worker {

    /**
     * Lock guarding slot, delivering, polling, schedule, and the worker's use
     * of client.
     */
    pthread_mutex_t lock;

    /**
     * Condition signalled when a job is placed in the slot, when the worker
     * is stopped, and when a delivery completes. It uses CLOCK_MONOTONIC, so
     * that the worker can wait for the next power state read with it.
     */
    pthread_cond_t cond;

    /**
     * The scheduling state of the worker.
     */
    guac_ipmi_worker_slot slot;

    /**
     * Whether a result is currently being written to the users of client.
     */
    bool delivering;

    /**
     * The worker's own copy of everything needed to open chassis sessions,
     * installed by guac_ipmi_worker_start().
     */
    guac_ipmi_chassis_config config;

    /**
     * The client whose users receive results and on whose behalf messages
     * are logged. Used only while the worker is not stopped.
     */
    guac_client* client;

    /**
     * The worker thread.
     */
    guac_thread thread;

    /**
     * Whether a GUAC_IPMI_JOB_POLL is running. Such a read leaves the slot
     * idle, so that a job submitted meanwhile is accepted rather than refused
     * as busy, and runs as soon as the read finishes.
     */
    bool polling;

    /**
     * The schedule of the power state reads the worker makes on its own.
     */
    guac_ipmi_schedule schedule;

} guac_ipmi_worker;

/**
 * Returns the power state a power action is expected to leave the chassis in.
 *
 * @param action
 *     The power action.
 *
 * @return
 *     GUAC_IPMI_POWER_STATE_ON for power-on, power-cycle and hard-reset,
 *     GUAC_IPMI_POWER_STATE_OFF for power-off and soft-shutdown, and
 *     GUAC_IPMI_POWER_STATE_UNKNOWN for an action which is not expected to
 *     change the power state (diagnostic-interrupt).
 */
guac_ipmi_power_state guac_ipmi_settle_expected_state(
        guac_ipmi_power_action action);

/**
 * Returns whether the given power state, read while following the given
 * power action, is the final state to announce. That is the case once the
 * expected state is read, or after any read for an action which has no
 * expected state. A power cycle is final only once on is read after off has
 * been seen, as many BMCs keep the power on for a moment after accepting the
 * command. A failed read is never final for an action with an expected
 * state.
 *
 * @param action
 *     The power action being followed.
 *
 * @param power
 *     The power state read.
 *
 * @param seen_off
 *     Whether the power state has been read as off since the action,
 *     including by this read.
 *
 * @return
 *     true if the state read is final, false if reads should continue.
 */
bool guac_ipmi_settle_reached(guac_ipmi_power_action action,
        guac_ipmi_power_state power, bool seen_off);

/**
 * Returns how long the given power action is followed by reads of the power
 * state.
 *
 * @param action
 *     The power action.
 *
 * @return
 *     The number of seconds after the action at which reads stop.
 */
int guac_ipmi_settle_window(guac_ipmi_power_action action);

/**
 * Returns the delay between the given power action and the first read of the
 * power state that follows it.
 *
 * @param action
 *     The power action.
 *
 * @return
 *     The delay, in seconds.
 */
int guac_ipmi_settle_first_delay(guac_ipmi_power_action action);

/**
 * Returns the delay before the next read of the power state following a power
 * action, given the delay before the previous one: twice as long, up to
 * GUAC_IPMI_SETTLE_MAX_DELAY.
 *
 * @param delay
 *     The previous delay, in seconds.
 *
 * @return
 *     The next delay, in seconds.
 */
int guac_ipmi_settle_next_delay(int delay);

/**
 * Initializes the given schedule: nothing is being followed, and the first
 * periodic read is due one status interval from now.
 *
 * @param schedule
 *     The schedule to initialize.
 *
 * @param status_interval
 *     The interval, in seconds, between periodic reads, or zero for none.
 *
 * @param now
 *     The current time.
 */
void guac_ipmi_schedule_init(guac_ipmi_schedule* schedule,
        int status_interval, const struct timespec* now);

/**
 * Returns when the next read of the power state is due: the next read
 * following a power action if one is being followed, or else the next
 * periodic read, if there are periodic reads.
 *
 * @param schedule
 *     The schedule to check.
 *
 * @param due
 *     Receives the time the next read is due, if any.
 *
 * @return
 *     true if a read is scheduled, false otherwise.
 */
bool guac_ipmi_schedule_due(const guac_ipmi_schedule* schedule,
        struct timespec* due);

/**
 * Updates the given schedule after a job, and returns what the job tells
 * every user about the power state. A successful power action starts
 * following its effect. A read made while an action is followed ends it once
 * guac_ipmi_settle_reached() is satisfied, announcing the state read, or once
 * the time allowed has run out, announcing that the action was not
 * confirmed (the state read is not announced, as it may be a state the
 * chassis is passing through). Any other read made while an action is
 * followed is announced only as a successful read, so that a passing state
 * is never announced as the final one. Every read pushes the next
 * periodic read back by the current poll delay, which doubles after each
 * failed read (up to GUAC_IPMI_MAX_POLL_DELAY, or the status interval if
 * longer) and returns to the status interval after a successful one.
 *
 * @param schedule
 *     The schedule to update.
 *
 * @param now
 *     The time the job finished.
 *
 * @param action
 *     The power action the job performed successfully, or
 *     GUAC_IPMI_POWER_NONE.
 *
 * @param power_read
 *     Whether the job read the power state.
 *
 * @param power
 *     The power state read, if power_read is true
 *     (GUAC_IPMI_POWER_STATE_UNKNOWN if the read failed).
 *
 * @return
 *     What to announce to every user.
 */
guac_ipmi_power_report guac_ipmi_schedule_update(guac_ipmi_schedule* schedule,
        const struct timespec* now, guac_ipmi_power_action action,
        bool power_read, guac_ipmi_power_state power);

/**
 * Submits a job to the given slot, without locking. The checks are applied in
 * this order: a slot which is not ready refuses the job; a pending job makes
 * the slot busy; a power action submitted while a System Event Log read is
 * running asks that read to stop and is accepted; any other running job makes
 * the slot busy; otherwise the job is accepted.
 *
 * @param slot
 *     The slot to submit the job to.
 *
 * @param job
 *     The job to submit. It is copied.
 *
 * @return
 *     The outcome of the submission.
 */
guac_ipmi_submit_result guac_ipmi_worker_slot_submit(
        guac_ipmi_worker_slot* slot, const guac_ipmi_job* job);

/**
 * Takes the pending job from the given slot, without locking, marking it as
 * running and clearing any earlier cancellation request. Nothing is taken
 * from a stopped slot, so a job queued during teardown is never started.
 *
 * @param slot
 *     The slot to take the job from.
 *
 * @param job
 *     The job structure which receives the taken job.
 *
 * @return
 *     true if a job was taken, false if the slot is empty or stopped.
 */
bool guac_ipmi_worker_slot_take(guac_ipmi_worker_slot* slot,
        guac_ipmi_job* job);

/**
 * Allocates a chassis worker for the given client and starts its thread. The
 * worker accepts no job until guac_ipmi_worker_start() is called.
 *
 * @param client
 *     The client whose users receive the results of the worker's jobs.
 *
 * @return
 *     The new worker, or NULL if its thread could not be started.
 */
guac_ipmi_worker* guac_ipmi_worker_create(guac_client* client);

/**
 * Installs a copy of the chassis configuration described by the given
 * settings and makes the worker ready, placing the given job (if any) in its
 * slot first so that no other job can run before it. Periodic reads of the
 * power state start one status interval later. Has no effect unless the
 * worker is in the GUAC_IPMI_WORKER_NOT_READY state.
 *
 * @param worker
 *     The worker to start.
 *
 * @param settings
 *     The settings describing the BMC. Every value needed is copied.
 *
 * @param first_job
 *     The job to run first, or NULL for none.
 */
void guac_ipmi_worker_start(guac_ipmi_worker* worker,
        const guac_ipmi_settings* settings, const guac_ipmi_job* first_job);

/**
 * Submits a job to the worker. This never waits for the BMC, and may be
 * called from user handlers.
 *
 * @param worker
 *     The worker to submit the job to.
 *
 * @param job
 *     The job to submit. It is copied.
 *
 * @return
 *     The outcome of the submission, as defined by
 *     guac_ipmi_worker_slot_submit().
 */
guac_ipmi_submit_result guac_ipmi_worker_submit(guac_ipmi_worker* worker,
        const guac_ipmi_job* job);

/**
 * Fills in the requester fields of the given job from the given user.
 *
 * @param job
 *     The job whose requester fields should be set.
 *
 * @param user
 *     The user requesting the job.
 */
void guac_ipmi_job_set_requester(guac_ipmi_job* job, guac_user* user);

/**
 * Stops the worker. No further job is accepted or started, and no result is
 * delivered afterward. If the worker is idle, its thread is joined and the
 * worker freed. If it is in the middle of a chassis operation, which may block
 * until the chassis session times out (including a read of the power state
 * the worker started itself), its thread is detached and the worker is
 * deliberately leaked: the thread exits on its own once the operation
 * returns, without touching the client. The plugin is kept loaded for this
 * reason (see guac_client_init()). Must be called only after every user has
 * left.
 *
 * @param worker
 *     The worker to stop.
 */
void guac_ipmi_worker_stop(guac_ipmi_worker* worker);

#endif
