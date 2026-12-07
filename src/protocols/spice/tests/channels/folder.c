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

#include "channels/file.h"

#include <CUnit/CUnit.h>
#include <guacamole/client.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/**
 * The number of open/close cycles performed by
 * test_folder__close_releases_slot(). This must exceed
 * GUAC_SPICE_FOLDER_MAX_FILES so that any file slot which is not released on
 * close eventually exhausts the folder.
 */
#define TEST_FOLDER_CYCLES (GUAC_SPICE_FOLDER_MAX_FILES * 2 + 1)

/**
 * Verifies that closing a file releases its slot. A closed or never-opened
 * file_id must not resolve to a file, closing it again must be a harmless
 * no-op, and repeated open/close cycles must never exhaust the folder.
 */
void test_folder__close_releases_slot(void) {

    char root[] = "/tmp/guac-spice-folder-test-XXXXXX";
    CU_ASSERT_PTR_NOT_NULL_FATAL(mkdtemp(root));

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_spice_folder* folder = guac_spice_folder_alloc(client, root, 0, 0, 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(folder);

    /* No file_id refers to a file before anything has been opened */
    CU_ASSERT_PTR_NULL(guac_spice_folder_get_file(folder, 0));
    CU_ASSERT_PTR_NULL(guac_spice_folder_get_file(folder, -1));
    CU_ASSERT_PTR_NULL(guac_spice_folder_get_file(folder,
                GUAC_SPICE_FOLDER_MAX_FILES));

    for (int i = 0; i < TEST_FOLDER_CYCLES; i++) {

        int file_id = guac_spice_folder_open(folder, "/test.txt",
                O_WRONLY | O_CREAT | O_TRUNC, 1, 0);
        CU_ASSERT_FATAL(file_id >= 0);
        CU_ASSERT_PTR_NOT_NULL(guac_spice_folder_get_file(folder, file_id));
        CU_ASSERT_EQUAL(folder->open_files, 1);

        guac_spice_folder_close(folder, file_id);
        CU_ASSERT_PTR_NULL(guac_spice_folder_get_file(folder, file_id));
        CU_ASSERT_EQUAL(folder->open_files, 0);

        /* A repeated close must neither double-free nor corrupt the count */
        guac_spice_folder_close(folder, file_id);
        CU_ASSERT_EQUAL(folder->open_files, 0);

    }

    /*
     * A directory read through guac_spice_folder_read_dir() is backed by a
     * directory stream which owns the descriptor. Closing it must release the
     * descriptor exactly once and free the slot.
     */
    int dir_id = guac_spice_folder_open(folder, "/", O_RDONLY, 0, 1);
    CU_ASSERT_FATAL(dir_id >= 0);
    guac_spice_folder_file* dir = guac_spice_folder_get_file(folder, dir_id);
    CU_ASSERT_PTR_NOT_NULL_FATAL(dir);
    int dir_fd = dir->fd;
    CU_ASSERT_PTR_NOT_NULL(guac_spice_folder_read_dir(folder, dir_id));
    guac_spice_folder_close(folder, dir_id);
    CU_ASSERT_PTR_NULL(guac_spice_folder_get_file(folder, dir_id));
    CU_ASSERT_PTR_NULL(guac_spice_folder_read_dir(folder, dir_id));
    CU_ASSERT_EQUAL(folder->open_files, 0);
    CU_ASSERT_EQUAL(fcntl(dir_fd, F_GETFD), -1);

    /* Freeing the folder must also release files which are still open */
    int file_id = guac_spice_folder_open(folder, "/test.txt", O_RDONLY, 0, 0);
    CU_ASSERT_FATAL(file_id >= 0);
    CU_ASSERT_EQUAL(folder->open_files, 1);
    guac_spice_folder_file* file = guac_spice_folder_get_file(folder, file_id);
    CU_ASSERT_PTR_NOT_NULL_FATAL(file);
    int open_fd = file->fd;
    CU_ASSERT(fcntl(open_fd, F_GETFD) != -1);
    guac_spice_folder_free(folder);
    CU_ASSERT_EQUAL(fcntl(open_fd, F_GETFD), -1);

    guac_client_free(client);

    char path[sizeof(root) + sizeof("/test.txt")];
    snprintf(path, sizeof(path), "%s/test.txt", root);
    unlink(path);
    rmdir(root);

}
