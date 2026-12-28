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

#include "argv.h"
#include "auth.h"
#include "vnc.h"

#include <guacamole/argv.h>
#include <guacamole/client.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/string.h>
#include <rfb/rfbclient.h>
#include <rfb/rfbproto.h>

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#ifdef ENABLE_VNC_X509
/**
 * Writes the given X509/VeNCrypt PEM data to a temporary file for
 * libvncclient, which accepts these credentials only as file paths.
 * The daemon administrator may select a private directory via TMPDIR.
 * The library opens the path after this callback returns, so the file
 * must remain linked until the connection settings are released.
 *
 * @param gc
 *     The Guacamole client associated with the current connection.
 *
 * @param contents
 *     The PEM contents to write.
 *
 * @return
 *     A newly allocated path to the temporary file, or NULL if no contents were
 *     provided or the file could not be written.
 */
static char* guac_vnc_write_x509_temp_file(guac_client* gc,
        const char* contents) {

    if (contents == NULL || contents[0] == '\0')
        return NULL;

    const char* directory = getenv("TMPDIR");
    if (directory == NULL || directory[0] == '\0')
        directory = "/tmp";

    char path[PATH_MAX];
    int size = snprintf(path, sizeof(path), "%s/guacamole-vnc-x509-XXXXXX",
            directory);
    if (directory[0] != '/' || size < 0 || (size_t) size >= sizeof(path)) {
        guac_client_log(gc, GUAC_LOG_WARNING,
                "Invalid temporary directory for X.509 credentials.");
        return NULL;
    }

    /* mkstemp() creates the file exclusively with owner-only access. */
    int fd = mkstemp(path);

    if (fd < 0) {
        guac_client_log(gc, GUAC_LOG_WARNING,
                "Unable to create temporary X509 credential file.");
        return NULL;
    }

    size_t length = strlen(contents);
    size_t offset = 0;
    while (offset < length) {
        ssize_t written = write(fd, contents + offset, length - offset);
        if (written == -1 && errno == EINTR)
            continue;
        if (written <= 0)
            break;
        offset += written;
    }

    if (close(fd) != 0 || offset != length) {
        guac_client_log(gc, GUAC_LOG_WARNING,
                "Unable to write temporary X509 credential file.");
        unlink(path);
        return NULL;
    }

    return guac_strdup(path);

}

/**
 * Returns the configured X509/VeNCrypt credential file path, creating a
 * temporary file from provided PEM contents if no explicit path was provided.
 *
 * @param gc
 *     The Guacamole client associated with the current connection.
 *
 * @param path
 *     The configured credential file path, if any.
 *
 * @param contents
 *     The configured PEM contents, if any.
 *
 * @param temp_file
 *     Storage for the generated temporary file path.
 *
 * @return
 *     A newly allocated credential file path, or NULL if neither path nor
 *     contents were provided or the temporary file could not be created.
 */
static char* guac_vnc_get_x509_file(guac_client* gc, const char* path,
        const char* contents, char** temp_file) {

    if (path != NULL && path[0] != '\0')
        return guac_strdup(path);

    if (*temp_file == NULL)
        *temp_file = guac_vnc_write_x509_temp_file(gc, contents);

    return guac_strdup(*temp_file);

}
#endif

char* guac_vnc_get_password(rfbClient* client) {
    guac_client* gc = rfbClientGetClientData(client, GUAC_VNC_CLIENT_KEY);
    guac_vnc_client* vnc_client = ((guac_vnc_client*) gc->data);
    guac_vnc_settings* settings = vnc_client->settings;
    
    /* If the client does not support the "required" instruction, just return
        the configuration data. */
    if (!guac_client_owner_supports_required(gc))
        return guac_strdup(settings->password);
    
    /* If password isn't around, prompt for it. */
    if (settings->password == NULL) {
        
        guac_argv_register(GUAC_VNC_ARGV_PASSWORD, guac_vnc_argv_callback, NULL, 0);
        
        const char* params[] = {GUAC_VNC_ARGV_PASSWORD, NULL};
        
        /* Send the request for password to the owner. */
        guac_client_owner_send_required(gc, params);
                
        /* Wait for the arguments to be returned */
        guac_argv_await(params);

    }
    
    return guac_strdup(settings->password);
    
}

#ifdef ENABLE_VNC_GENERIC_CREDENTIALS
rfbCredential* guac_vnc_get_credentials(rfbClient* client, int credentialType) {
    
    guac_client* gc = rfbClientGetClientData(client, GUAC_VNC_CLIENT_KEY);
    guac_vnc_client* vnc_client = ((guac_vnc_client*) gc->data);
    guac_vnc_settings* settings = vnc_client->settings;
    
    /* Handle request for Username/Password credentials */
    if (credentialType == rfbCredentialTypeUser) {
        rfbCredential *creds = malloc(sizeof(rfbCredential));
        
        /* If the client supports the "required" instruction, prompt for and
           update those. */
        if (guac_client_owner_supports_required(gc)) {
            char* params[3] = {NULL};
            int i = 0;

            /* Check if username is not provided. */
            if (settings->username == NULL) {
                guac_argv_register(GUAC_VNC_ARGV_USERNAME, guac_vnc_argv_callback, NULL, 0);
                params[i] = GUAC_VNC_ARGV_USERNAME;
                i++;
            }

            /* Check if password is not provided. */
            if (settings->password == NULL) {
                guac_argv_register(GUAC_VNC_ARGV_PASSWORD, guac_vnc_argv_callback, NULL, 0);
                params[i] = GUAC_VNC_ARGV_PASSWORD;
                i++;
            }

            params[i] = NULL;

            /* If we have empty parameters, request them and await response. */
            if (i > 0) {
                guac_client_owner_send_required(gc, (const char**) params);
                guac_argv_await((const char**) params);
            }
        }
        
        /* Copy the values and return the credential set. */
        creds->userCredential.username = guac_strdup(settings->username);
        creds->userCredential.password = guac_strdup(settings->password);
        return creds;
        
    }

#ifdef ENABLE_VNC_X509
    /* Handle request for X509/VeNCrypt credentials. libvncclient requests
       these before continuing to username/password credentials for security
       types like X509Plain. */
    if (credentialType == rfbCredentialTypeX509) {
        rfbCredential* creds = calloc(1, sizeof(rfbCredential));

        if (creds == NULL)
            return NULL;

        creds->x509Credential.x509CACertFile =
            guac_vnc_get_x509_file(gc, settings->x509_ca_cert,
                    settings->x509_ca_cert_contents,
                    &settings->x509_ca_cert_temp_file);
        creds->x509Credential.x509CACrlFile =
            guac_vnc_get_x509_file(gc, settings->x509_ca_crl,
                    settings->x509_ca_crl_contents,
                    &settings->x509_ca_crl_temp_file);
        creds->x509Credential.x509ClientCertFile =
            guac_vnc_get_x509_file(gc, settings->x509_client_cert,
                    settings->x509_client_cert_contents,
                    &settings->x509_client_cert_temp_file);
        creds->x509Credential.x509ClientKeyFile =
            guac_vnc_get_x509_file(gc, settings->x509_client_key,
                    settings->x509_client_key_contents,
                    &settings->x509_client_key_temp_file);
        /* Never silently drop credentials if writing a PEM file failed. */
        if ((settings->x509_ca_cert_contents && *settings->x509_ca_cert_contents
                    && !creds->x509Credential.x509CACertFile)
                || (settings->x509_ca_crl_contents && *settings->x509_ca_crl_contents
                    && !creds->x509Credential.x509CACrlFile)
                || (settings->x509_client_cert_contents && *settings->x509_client_cert_contents
                    && !creds->x509Credential.x509ClientCertFile)
                || (settings->x509_client_key_contents && *settings->x509_client_key_contents
                    && !creds->x509Credential.x509ClientKeyFile)) {
            free(creds->x509Credential.x509CACertFile);
            free(creds->x509Credential.x509CACrlFile);
            free(creds->x509Credential.x509ClientCertFile);
            free(creds->x509Credential.x509ClientKeyFile);
            free(creds);
            return NULL;
        }

#ifdef ENABLE_VNC_X509_CRL_MODE
        /* Check the full chain only when a CRL was explicitly supplied. */
        creds->x509Credential.x509CrlVerifyMode =
            creds->x509Credential.x509CACrlFile
                ? rfbX509CrlVerifyAll : rfbX509CrlVerifyNone;
#endif

        return creds;

    }
#endif

    guac_client_abort(gc, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
            "Unsupported credential type requested.");
    guac_client_log(gc, GUAC_LOG_DEBUG,
            "Unable to provide requested type of credential: %d.",
            credentialType);
    return NULL;
    
}
#endif
