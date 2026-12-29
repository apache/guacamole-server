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

#include "common/json.h"

#include <CUnit/CUnit.h>
#include <string.h>

/**
 * Small objects fit in the output buffer without requiring a user or stream.
 * Exercise both empty and non-empty listings, including in NDEBUG builds.
 */
void test_json__object(void) {

    guac_common_json_state state;
    guac_common_json_begin_object(NULL, NULL, &state);
    guac_common_json_end_object(NULL, NULL, &state);
    CU_ASSERT_EQUAL(state.size, 2);
    CU_ASSERT_EQUAL(memcmp(state.buffer, "{}", 2), 0);

    const char expected[] = "{\"file\":\"text/plain\"}";
    guac_common_json_begin_object(NULL, NULL, &state);
    guac_common_json_write_property(NULL, NULL, &state, "file", "text/plain");
    guac_common_json_end_object(NULL, NULL, &state);
    CU_ASSERT_EQUAL(state.size, sizeof(expected) - 1);
    CU_ASSERT_EQUAL(memcmp(state.buffer, expected, sizeof(expected) - 1), 0);

}
