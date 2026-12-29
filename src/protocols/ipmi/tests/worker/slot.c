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

#include "worker.h"

#include <CUnit/CUnit.h>

#include <string.h>

/**
 * Returns a slot in the given lifecycle state, with nothing pending or
 * running.
 *
 * @param state
 *     The lifecycle state of the slot.
 *
 * @return
 *     The initialized slot.
 */
static guac_ipmi_worker_slot test_slot_init(guac_ipmi_worker_state state) {

    guac_ipmi_worker_slot slot;
    memset(&slot, 0, sizeof(slot));
    slot.state = state;
    slot.pending.type = GUAC_IPMI_JOB_NONE;
    slot.running = GUAC_IPMI_JOB_NONE;
    return slot;

}

/**
 * Returns a job of the given type, with a recognizable request ID.
 *
 * @param type
 *     The type of the job.
 *
 * @param request_id
 *     The request ID of the job.
 *
 * @return
 *     The initialized job.
 */
static guac_ipmi_job test_slot_job(guac_ipmi_job_type type,
        const char* request_id) {

    guac_ipmi_job job;
    memset(&job, 0, sizeof(job));
    job.type = type;
    strcpy(job.request_id, request_id);
    return job;

}

/**
 * Verifies that an empty, ready slot accepts a job, and that taking it marks
 * it as running and empties the slot.
 */
void test_slot__submit_empty(void) {

    guac_ipmi_worker_slot slot = test_slot_init(GUAC_IPMI_WORKER_READY);
    guac_ipmi_job job = test_slot_job(GUAC_IPMI_JOB_STATUS, "a");
    guac_ipmi_job taken;

    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &job),
            GUAC_IPMI_SUBMIT_OK);
    CU_ASSERT_EQUAL(slot.pending.type, GUAC_IPMI_JOB_STATUS);

    CU_ASSERT_TRUE(guac_ipmi_worker_slot_take(&slot, &taken));
    CU_ASSERT_EQUAL(taken.type, GUAC_IPMI_JOB_STATUS);
    CU_ASSERT_STRING_EQUAL(taken.request_id, "a");
    CU_ASSERT_EQUAL(slot.running, GUAC_IPMI_JOB_STATUS);
    CU_ASSERT_EQUAL(slot.pending.type, GUAC_IPMI_JOB_NONE);

    /* Nothing more to take */
    CU_ASSERT_FALSE(guac_ipmi_worker_slot_take(&slot, &taken));

}

/**
 * Verifies that a pending job, or a running job other than a System Event
 * Log read, makes the slot busy without disturbing the pending job.
 */
void test_slot__submit_busy(void) {

    guac_ipmi_worker_slot slot = test_slot_init(GUAC_IPMI_WORKER_READY);
    guac_ipmi_job first = test_slot_job(GUAC_IPMI_JOB_IDENTIFY, "first");
    guac_ipmi_job second = test_slot_job(GUAC_IPMI_JOB_STATUS, "second");
    guac_ipmi_job power = test_slot_job(GUAC_IPMI_JOB_POWER, "power");
    guac_ipmi_job taken;

    /* Pending job */
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &first),
            GUAC_IPMI_SUBMIT_OK);
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &second),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_STRING_EQUAL(slot.pending.request_id, "first");

    /* Running job (not a SEL read): even a power action must wait */
    CU_ASSERT_TRUE(guac_ipmi_worker_slot_take(&slot, &taken));
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &second),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_FALSE(slot.cancel_running);
    CU_ASSERT_EQUAL(slot.pending.type, GUAC_IPMI_JOB_NONE);

    /* Once the worker is idle again, jobs are accepted */
    slot.running = GUAC_IPMI_JOB_NONE;
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &second),
            GUAC_IPMI_SUBMIT_OK);

}

/**
 * Verifies that a slot which is not ready refuses every job, including the
 * connect actions and power actions.
 */
void test_slot__submit_not_ready(void) {

    guac_ipmi_worker_slot slot = test_slot_init(GUAC_IPMI_WORKER_NOT_READY);
    guac_ipmi_job status = test_slot_job(GUAC_IPMI_JOB_STATUS, "s");
    guac_ipmi_job power = test_slot_job(GUAC_IPMI_JOB_POWER, "p");
    guac_ipmi_job taken;

    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &status),
            GUAC_IPMI_SUBMIT_NOT_READY);
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power),
            GUAC_IPMI_SUBMIT_NOT_READY);
    CU_ASSERT_EQUAL(slot.pending.type, GUAC_IPMI_JOB_NONE);
    CU_ASSERT_FALSE(guac_ipmi_worker_slot_take(&slot, &taken));

}

/**
 * Verifies that a stopped slot refuses every job, and that a job already
 * pending when the slot stopped is never taken.
 */
void test_slot__submit_stopped(void) {

    guac_ipmi_worker_slot slot = test_slot_init(GUAC_IPMI_WORKER_READY);
    guac_ipmi_job status = test_slot_job(GUAC_IPMI_JOB_STATUS, "s");
    guac_ipmi_job power = test_slot_job(GUAC_IPMI_JOB_POWER, "p");
    guac_ipmi_job taken;

    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &status),
            GUAC_IPMI_SUBMIT_OK);

    slot.state = GUAC_IPMI_WORKER_STOPPED;
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power),
            GUAC_IPMI_SUBMIT_STOPPED);
    CU_ASSERT_FALSE(guac_ipmi_worker_slot_take(&slot, &taken));
    CU_ASSERT_EQUAL(slot.running, GUAC_IPMI_JOB_NONE);

}

/**
 * Verifies that a power action submitted while a System Event Log read is
 * running asks the read to stop and is accepted, that only power actions do
 * so, and that taking the next job clears the cancellation request.
 */
void test_slot__sel_preempt(void) {

    guac_ipmi_worker_slot slot = test_slot_init(GUAC_IPMI_WORKER_READY);
    guac_ipmi_job sel = test_slot_job(GUAC_IPMI_JOB_SEL, "sel");
    guac_ipmi_job status = test_slot_job(GUAC_IPMI_JOB_STATUS, "status");
    guac_ipmi_job power = test_slot_job(GUAC_IPMI_JOB_POWER, "power");
    guac_ipmi_job power2 = test_slot_job(GUAC_IPMI_JOB_POWER, "power2");
    guac_ipmi_job taken;

    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &sel),
            GUAC_IPMI_SUBMIT_OK);
    CU_ASSERT_TRUE(guac_ipmi_worker_slot_take(&slot, &taken));
    CU_ASSERT_EQUAL(slot.running, GUAC_IPMI_JOB_SEL);

    /* Non-power jobs do not preempt the read */
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &status),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_FALSE(slot.cancel_running);

    /* A power action does */
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power),
            GUAC_IPMI_SUBMIT_OK);
    CU_ASSERT_TRUE(slot.cancel_running);
    CU_ASSERT_STRING_EQUAL(slot.pending.request_id, "power");

    /* A second power action finds the slot occupied */
    CU_ASSERT_EQUAL(guac_ipmi_worker_slot_submit(&slot, &power2),
            GUAC_IPMI_SUBMIT_BUSY);
    CU_ASSERT_STRING_EQUAL(slot.pending.request_id, "power");

    /* The read stops; the power action runs next with the request cleared */
    slot.running = GUAC_IPMI_JOB_NONE;
    CU_ASSERT_TRUE(guac_ipmi_worker_slot_take(&slot, &taken));
    CU_ASSERT_STRING_EQUAL(taken.request_id, "power");
    CU_ASSERT_EQUAL(slot.running, GUAC_IPMI_JOB_POWER);
    CU_ASSERT_FALSE(slot.cancel_running);

}
