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

#include <stdbool.h>
#include <time.h>

/**
 * Returns a time the given number of seconds after an arbitrary origin.
 *
 * @param seconds
 *     The number of seconds after the origin.
 *
 * @return
 *     The time.
 */
static struct timespec at(int seconds) {
    struct timespec time = { .tv_sec = 1000 + seconds, .tv_nsec = 0 };
    return time;
}

/**
 * Returns the number of seconds after the origin of at() at which the next
 * read of the given schedule is due, or -1 if none is scheduled.
 *
 * @param schedule
 *     The schedule to check.
 *
 * @return
 *     The second at which the next read is due, or -1.
 */
static int due(const guac_ipmi_schedule* schedule) {
    struct timespec time;
    if (!guac_ipmi_schedule_due(schedule, &time))
        return -1;
    return (int) (time.tv_sec - 1000);
}

/**
 * Reports a read of the given power state at the given second.
 *
 * @param schedule
 *     The schedule to update.
 *
 * @param seconds
 *     The second at which the read finished.
 *
 * @param power
 *     The power state read.
 *
 * @return
 *     What guac_ipmi_schedule_update() decided to announce.
 */
static guac_ipmi_power_report read_at(guac_ipmi_schedule* schedule,
        int seconds, guac_ipmi_power_state power) {
    struct timespec now = at(seconds);
    return guac_ipmi_schedule_update(schedule, &now, GUAC_IPMI_POWER_NONE,
            true, power);
}

/**
 * Reports a successful power action at the given second.
 *
 * @param schedule
 *     The schedule to update.
 *
 * @param seconds
 *     The second at which the action finished.
 *
 * @param action
 *     The power action.
 *
 * @return
 *     What guac_ipmi_schedule_update() decided to announce.
 */
static guac_ipmi_power_report action_at(guac_ipmi_schedule* schedule,
        int seconds, guac_ipmi_power_action action) {
    struct timespec now = at(seconds);
    return guac_ipmi_schedule_update(schedule, &now, action, false,
            GUAC_IPMI_POWER_STATE_UNKNOWN);
}

/**
 * Returns a schedule with the given status interval, initialized at second 0.
 *
 * @param interval
 *     The status interval, in seconds.
 *
 * @return
 *     The schedule.
 */
static guac_ipmi_schedule schedule_with(int interval) {
    guac_ipmi_schedule schedule;
    struct timespec now = at(0);
    guac_ipmi_schedule_init(&schedule, interval, &now);
    return schedule;
}

/**
 * Verifies that periodic reads are due one interval after the start and after
 * each read, and that there are none with an interval of 0.
 */
void test_schedule__periodic(void) {

    guac_ipmi_schedule s = schedule_with(30);
    CU_ASSERT_EQUAL(due(&s), 30);
    CU_ASSERT_EQUAL(read_at(&s, 30, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(due(&s), 60);

    s = schedule_with(0);
    CU_ASSERT_EQUAL(due(&s), -1);
    CU_ASSERT_EQUAL(read_at(&s, 5, GUAC_IPMI_POWER_STATE_OFF),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(due(&s), -1);

}

/**
 * Verifies the cycle seen-off rule: an "on" read before the power drops only
 * counts as a read, and the cycle settles on the first "on" after "off".
 */
void test_schedule__cycle_seen_off(void) {

    guac_ipmi_schedule s = schedule_with(30);
    CU_ASSERT_EQUAL(action_at(&s, 0, GUAC_IPMI_POWER_CYCLE),
            GUAC_IPMI_POWER_REPORT_PENDING);
    CU_ASSERT_EQUAL(due(&s), 1);

    /* Still on: the BMC has not dropped the power yet */
    CU_ASSERT_EQUAL(read_at(&s, 1, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_CHECKED);
    CU_ASSERT_EQUAL(due(&s), 3);

    CU_ASSERT_EQUAL(read_at(&s, 3, GUAC_IPMI_POWER_STATE_OFF),
            GUAC_IPMI_POWER_REPORT_CHECKED);
    CU_ASSERT_EQUAL(due(&s), 7);

    CU_ASSERT_EQUAL(read_at(&s, 7, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);
    CU_ASSERT_EQUAL(due(&s), 37);

}

/**
 * Verifies that a cycle never read as off is reported as not confirmed when
 * the time allowed runs out, rather than settling on the "on" read then, that
 * the last read is clamped to that deadline, and that periodic reads resume
 * afterwards.
 */
void test_schedule__deadline(void) {

    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_CYCLE);

    /* Reads at 1, 3, 7, 15 and 23; the next would be 31 */
    static const int reads[] = { 1, 3, 7, 15, 23 };
    static const int next[] = { 3, 7, 15, 23, 30 };
    for (int i = 0; i < 5; i++) {
        CU_ASSERT_EQUAL(read_at(&s, reads[i], GUAC_IPMI_POWER_STATE_ON),
                GUAC_IPMI_POWER_REPORT_CHECKED);
        CU_ASSERT_EQUAL(due(&s), next[i]);
    }

    CU_ASSERT_EQUAL(read_at(&s, 30, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_UNCONFIRMED);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);
    CU_ASSERT_EQUAL(due(&s), 60);

    /* The next periodic read announces the real state */
    CU_ASSERT_EQUAL(read_at(&s, 60, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);

}

/**
 * Verifies that actions other than a cycle which never reach their expected
 * state are also reported as not confirmed when the time allowed runs out,
 * including when the last read fails, while an action whose expected state
 * is read at the deadline settles normally.
 */
void test_schedule__deadline_unconfirmed(void) {

    /* Power off, still read as on at the deadline */
    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_OFF);
    CU_ASSERT_EQUAL(read_at(&s, 23, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_CHECKED);
    CU_ASSERT_EQUAL(read_at(&s, 30, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_UNCONFIRMED);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);

    /* Soft shutdown, with the last read failing at its longer deadline */
    s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_SOFT_SHUTDOWN);
    CU_ASSERT_EQUAL(read_at(&s, 30, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_CHECKED);
    CU_ASSERT_EQUAL(read_at(&s, GUAC_IPMI_SETTLE_SOFT_SHUTDOWN_WINDOW,
                GUAC_IPMI_POWER_STATE_UNKNOWN),
            GUAC_IPMI_POWER_REPORT_UNCONFIRMED);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);

    /* Power on, read as on exactly at the deadline */
    s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_ON);
    CU_ASSERT_EQUAL(read_at(&s, 30, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);

}

/**
 * Verifies that a job which reads nothing leaves an action being followed
 * untouched, and that a user's read in the middle counts like any other.
 */
void test_schedule__user_job_mid_settle(void) {

    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_OFF);

    struct timespec now = at(1);
    CU_ASSERT_EQUAL(guac_ipmi_schedule_update(&s, &now, GUAC_IPMI_POWER_NONE,
                false, GUAC_IPMI_POWER_STATE_UNKNOWN),
            GUAC_IPMI_POWER_REPORT_NONE);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_OFF);
    CU_ASSERT_EQUAL(due(&s), 1);

    /* A refresh at 1 which still reads "on" */
    CU_ASSERT_EQUAL(read_at(&s, 1, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_CHECKED);
    CU_ASSERT_EQUAL(due(&s), 3);

    CU_ASSERT_EQUAL(read_at(&s, 3, GUAC_IPMI_POWER_STATE_OFF),
            GUAC_IPMI_POWER_REPORT_STATE);

}

/**
 * Verifies that a failed read in the middle of a settle announces nothing and
 * keeps following the action.
 */
void test_schedule__failed_read_mid_settle(void) {

    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_ON);

    CU_ASSERT_EQUAL(read_at(&s, 1, GUAC_IPMI_POWER_STATE_UNKNOWN),
            GUAC_IPMI_POWER_REPORT_NONE);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_ON);
    CU_ASSERT_EQUAL(due(&s), 3);

    CU_ASSERT_EQUAL(read_at(&s, 3, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);

}

/**
 * Verifies that a new power action replaces the one being followed, including
 * whatever the earlier one had seen.
 */
void test_schedule__new_action_replaces(void) {

    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_CYCLE);
    read_at(&s, 1, GUAC_IPMI_POWER_STATE_OFF);
    CU_ASSERT_TRUE(s.settle_seen_off);

    CU_ASSERT_EQUAL(action_at(&s, 2, GUAC_IPMI_POWER_CYCLE),
            GUAC_IPMI_POWER_REPORT_PENDING);
    CU_ASSERT_FALSE(s.settle_seen_off);
    CU_ASSERT_EQUAL(due(&s), 3);

    /* The earlier "off" no longer counts */
    CU_ASSERT_EQUAL(read_at(&s, 3, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_CHECKED);

    CU_ASSERT_EQUAL(action_at(&s, 4, GUAC_IPMI_POWER_SOFT_SHUTDOWN),
            GUAC_IPMI_POWER_REPORT_PENDING);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_SOFT_SHUTDOWN);

}

/**
 * Verifies that a diagnostic interrupt is followed by a single read two
 * seconds later, whatever it returns.
 */
void test_schedule__diagnostic_interrupt(void) {

    guac_ipmi_schedule s = schedule_with(30);
    action_at(&s, 0, GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT);
    CU_ASSERT_EQUAL(due(&s), 2);

    CU_ASSERT_EQUAL(read_at(&s, 2, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(s.settle_action, GUAC_IPMI_POWER_NONE);

}

/**
 * Verifies that periodic reads back off while reads fail, up to
 * GUAC_IPMI_MAX_POLL_DELAY, and return to the status interval after a
 * successful read. An interval longer than the cap is never shortened.
 */
void test_schedule__poll_backoff(void) {

    guac_ipmi_schedule s = schedule_with(30);

    static const int delays[] = { 60, 120, 240, 300, 300 };
    int now = 30;
    for (int i = 0; i < 5; i++) {
        CU_ASSERT_EQUAL(read_at(&s, now, GUAC_IPMI_POWER_STATE_UNKNOWN),
                GUAC_IPMI_POWER_REPORT_STATE);
        CU_ASSERT_EQUAL(due(&s), now + delays[i]);
        now += delays[i];
    }

    CU_ASSERT_EQUAL(read_at(&s, now, GUAC_IPMI_POWER_STATE_ON),
            GUAC_IPMI_POWER_REPORT_STATE);
    CU_ASSERT_EQUAL(due(&s), now + 30);

    s = schedule_with(3600);
    read_at(&s, 3600, GUAC_IPMI_POWER_STATE_UNKNOWN);
    CU_ASSERT_EQUAL(due(&s), 7200);

}
