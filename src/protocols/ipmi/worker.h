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
 * The kinds of chassis operation performed by the worker.
 */
typedef enum guac_ipmi_job_type {

    /**
     * No job. Marks an empty slot or an idle worker.
     */
    GUAC_IPMI_JOB_NONE,

    /**
     * A chassis power action (guac_ipmi_job.action), followed by a read of
     * the chassis power state, which is broadcast to every user.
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
     * device override and power-on-connect action, followed by a read of the
     * chassis power state, which is broadcast to every user.
     */
    GUAC_IPMI_JOB_CONNECT_ACTIONS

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
 * The chassis worker: a single thread performing every chassis operation of a
 * connection, one at a time, so that no user handler ever waits on the BMC.
 */
typedef struct guac_ipmi_worker {

    /**
     * Lock guarding slot, delivering and the worker's use of client.
     */
    pthread_mutex_t lock;

    /**
     * Condition signalled when a job is placed in the slot, when the worker
     * is stopped, and when a delivery completes.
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

} guac_ipmi_worker;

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
 * slot first so that no other job can run before it. Has no effect unless the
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
 * until the chassis session times out, its thread is detached and the worker
 * is deliberately leaked: the thread exits on its own once the operation
 * returns, without touching the client. The plugin is kept loaded for this
 * reason (see guac_client_init()). Must be called only after every user has
 * left.
 *
 * @param worker
 *     The worker to stop.
 */
void guac_ipmi_worker_stop(guac_ipmi_worker* worker);

#endif
