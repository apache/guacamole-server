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

#include "auth.h"
#include "vnc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef ENABLE_VNC_X509
/* Test assertions must remain active even when guacd is built with NDEBUG. */
#undef NDEBUG
#include <assert.h>

/**
 * Releases an X.509 response as libvncclient does after the handshake.
 *
 * @param credentials
 *     The response returned by guac_vnc_get_credentials().
 */
static void free_response(rfbCredential* credentials) {
    free(credentials->x509Credential.x509CACertFile);
    free(credentials->x509Credential.x509CACrlFile);
    free(credentials->x509Credential.x509ClientCertFile);
    free(credentials->x509Credential.x509ClientKeyFile);
    free(credentials);
}

/**
 * Verifies path precedence, temporary credential permissions, reuse, CRL
 * mode selection and removal after the connection settings are released.
 *
 * @param client
 *     A disposable RFB client with Guacamole settings attached.
 *
 * @param settings
 *     The settings owned by this test. Freed before this function returns.
 */
static void check_credentials(rfbClient* client, guac_vnc_settings* settings) {

    settings->x509_ca_cert = strdup("/test.pem");
    settings->x509_ca_cert_contents = strdup("ignored");
    rfbCredential* initial = guac_vnc_get_credentials(client, rfbCredentialTypeX509);
    assert(initial != NULL);
    assert(!strcmp(initial->x509Credential.x509CACertFile, "/test.pem"));
    assert(settings->x509_ca_cert_temp_file == NULL);
    assert(initial->x509Credential.x509CACrlFile == NULL);
#ifdef ENABLE_VNC_X509_CRL_MODE
    assert(initial->x509Credential.x509CrlVerifyMode == rfbX509CrlVerifyNone);
#endif
    free_response(initial);

    settings->x509_ca_crl_contents = strdup("crl");
    settings->x509_client_cert_contents = strdup("crt");
    settings->x509_client_key_contents = strdup("key");

    char* paths[3] = {NULL};
    for (int i = 0; i < 2; i++) {
        rfbCredential* response = guac_vnc_get_credentials(client, rfbCredentialTypeX509);
        assert(response != NULL);
#ifdef ENABLE_VNC_X509_CRL_MODE
        assert(response->x509Credential.x509CrlVerifyMode == rfbX509CrlVerifyAll);
#endif
        const char* files[] = {
            response->x509Credential.x509CACrlFile,
            response->x509Credential.x509ClientCertFile,
            response->x509Credential.x509ClientKeyFile
        };
        for (int j = 0; j < 3; j++) {
            struct stat info;
            assert(files[j] != NULL);
            assert(stat(files[j], &info) == 0);
            assert((info.st_mode & 0777) == 0600);
            assert(info.st_size == 3);
            if (i == 0)
                paths[j] = strdup(files[j]);
            assert(!strcmp(paths[j], files[j]));
        }
        free_response(response);
    }

    guac_vnc_settings_free(settings);
    for (int j = 0; j < 3; j++) {
        assert(access(paths[j], F_OK) < 0);
        free(paths[j]);
    }

}

/**
 * Provides the disposable password passed by the optional handshake test.
 *
 * @param client
 *     The RFB client requesting the password.
 *
 * @return
 *     A copy of the password to be freed by libvncclient.
 */
static char* test_password(rfbClient* client) {
    return strdup(getenv("TEST_VNC_PASSWORD"));
}

/**
 * Connects to the supplied loopback endpoint and verifies both the expected
 * trust decision and cleanup of the inline CA after success or rejection.
 * libvncclient releases its own client upon connection failure.
 *
 * @param client
 *     An initialized RFB client, released during the test.
 *
 * @param settings
 *     The settings to populate and free.
 *
 * @param argv
 *     Program name, endpoint and CA file passed by tests/handshake.py.
 */
static void check_handshake(rfbClient* client, guac_vnc_settings* settings,
        char** argv) {

    char pem[8192] = {0};
    FILE* file = fopen(argv[2], "r");
    assert(file != NULL);
    size_t length = fread(pem, 1, sizeof(pem) - 1, file);
    assert(length > 0 && feof(file));
    fclose(file);
    settings->x509_ca_cert_contents = strdup(pem);
    const char* crl = getenv("TEST_VNC_CRL");
    if (crl != NULL)
        settings->x509_ca_crl = strdup(crl);

    assert(getenv("TEST_VNC_PASSWORD") != NULL);
    client->GetCredential = guac_vnc_get_credentials;
    client->GetPassword = test_password;
    int count = 2;
    int connected = rfbInitClient(client, &count, argv);
    assert(!!connected == (getenv("TEST_VNC_UNTRUSTED") == NULL));
    assert(settings->x509_ca_cert_temp_file != NULL);
    char* path = strdup(settings->x509_ca_cert_temp_file);
    if (connected) {
        assert(client->width == 800 && client->height == 600);
        free(client->frameBuffer);
        rfbClientCleanup(client);
    }

    guac_vnc_settings_free(settings);
    assert(access(path, F_OK) < 0);
    free(path);

}
#endif

/**
 * Exercises local credentials by default, or an optional loopback peer.
 *
 * @param argc
 *     One for local checks or three for a handshake.
 *
 * @param argv
 *     Program name followed optionally by the endpoint and CA file.
 *
 * @return
 *     Zero on success or Automake skip status 77 if X.509 is unavailable.
 */
int main(int argc, char** argv) {
#ifdef ENABLE_VNC_X509
    guac_client gc = {0};
    guac_vnc_client vnc = {0};
    gc.data = &vnc;
    vnc.settings = calloc(1, sizeof(guac_vnc_settings));
    assert(vnc.settings != NULL);
    rfbClient* client = rfbGetClient(8, 3, 4);
    assert(client != NULL);
    rfbClientSetClientData(client, GUAC_VNC_CLIENT_KEY, &gc);
    if (argc == 3) {
        check_handshake(client, vnc.settings, argv);
        return 0;
    }
    assert(argc == 1);
    check_credentials(client, vnc.settings);

    /* A failed temporary write must not silently omit the configured CRL. */
    vnc.settings = calloc(1, sizeof(guac_vnc_settings));
    assert(vnc.settings != NULL);
    vnc.settings->x509_ca_crl_contents = strdup("crl");
    assert(setenv("TMPDIR", "relative", 1) == 0);
    assert(guac_vnc_get_credentials(client, rfbCredentialTypeX509) == NULL);
    assert(vnc.settings->x509_ca_crl_temp_file == NULL);
    guac_vnc_settings_free(vnc.settings);
    rfbClientCleanup(client);
    return 0;
#else
    return 77;
#endif
}
