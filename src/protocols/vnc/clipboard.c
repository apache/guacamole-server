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

#include "client.h"
#include "clipboard.h"
#include "common/clipboard.h"
#include "common/iconv.h"
#include "user.h"
#include "vnc.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/stream.h>
#include <guacamole/user.h>
#include <rfb/rfbclient.h>
#include <rfb/rfbconfig.h>
#include <rfb/rfbproto.h>

int guac_vnc_set_clipboard_encoding(guac_client* client,
        const char* name) {

    guac_vnc_client* vnc_client = (guac_vnc_client*) client->data;

    /* Use ISO8859-1 if explicitly selected or NULL */
    if (name == NULL || strcmp(name, "ISO8859-1") == 0) {
        vnc_client->clipboard_reader = GUAC_READ_ISO8859_1;
        vnc_client->clipboard_writer = GUAC_WRITE_ISO8859_1;
        return 0;
    }

    /* UTF-8 */
    if (strcmp(name, "UTF-8") == 0) {
        vnc_client->clipboard_reader = GUAC_READ_UTF8;
        vnc_client->clipboard_writer = GUAC_WRITE_UTF8;
        return 1;
    }

    /* UTF-16 */
    if (strcmp(name, "UTF-16") == 0) {
        vnc_client->clipboard_reader = GUAC_READ_UTF16;
        vnc_client->clipboard_writer = GUAC_WRITE_UTF16;
        return 1;
    }

    /* CP1252 */
    if (strcmp(name, "CP1252") == 0) {
        vnc_client->clipboard_reader = GUAC_READ_CP1252;
        vnc_client->clipboard_writer = GUAC_WRITE_CP1252;
        return 1;
    }

    /* MacRoman */
    if (strcmp(name, "MacRoman") == 0) {
        vnc_client->clipboard_reader = GUAC_READ_MACROMAN;
        vnc_client->clipboard_writer = GUAC_WRITE_MACROMAN;
        return 1;
    }

    /* If encoding unrecognized, warn and default to ISO8859-1 */
    guac_client_log(client, GUAC_LOG_WARNING,
            "Encoding '%s' is invalid. Defaulting to ISO8859-1.", name);

    vnc_client->clipboard_reader = GUAC_READ_ISO8859_1;
    vnc_client->clipboard_writer = GUAC_WRITE_ISO8859_1;
    return 0;

}

int guac_vnc_clipboard_handler(guac_user* user, guac_stream* stream,
        char* mimetype) {

    guac_vnc_client* vnc_client = (guac_vnc_client*) user->client->data;

    /* Ignore stream creation if no clipboard structure is available to handle
     * received data */
    guac_common_clipboard* clipboard = vnc_client->clipboard;
    if (clipboard == NULL)
        return 0;

    /* Clear clipboard and prepare for new data */
    guac_common_clipboard_reset(clipboard, mimetype);

    /* Set handlers for clipboard stream */
    stream->blob_handler = guac_vnc_clipboard_blob_handler;
    stream->end_handler = guac_vnc_clipboard_end_handler;

    /* Report clipboard within recording */
    if (vnc_client->recording != NULL)
        guac_recording_report_clipboard_begin(vnc_client->recording, stream,
                mimetype);

    return 0;
}

int guac_vnc_clipboard_blob_handler(guac_user* user, guac_stream* stream,
        void* data, int length) {
    
    guac_vnc_client* vnc_client = (guac_vnc_client*) user->client->data;

    /* Ignore received data if no clipboard structure is available to handle
     * that data */
    guac_common_clipboard* clipboard = vnc_client->clipboard;
    if (clipboard == NULL)
        return 0;

    /* Report clipboard blob within recording */
    if (vnc_client->recording != NULL)
        guac_recording_report_clipboard_blob(vnc_client->recording, stream, data, length);

    /* Append new data */
    guac_common_clipboard_append(clipboard, (char*) data, length);

    return 0;
}

int guac_vnc_clipboard_end_handler(guac_user* user, guac_stream* stream) {

    guac_vnc_client* vnc_client = (guac_vnc_client*) user->client->data;

    /* Ignore end of stream if no clipboard structure is available to handle
     * the data that was received */
    guac_common_clipboard* clipboard = vnc_client->clipboard;
    if (clipboard == NULL)
        return 0;

    /* Report clipboard stream end within recording */
    if (vnc_client->recording != NULL)
        guac_recording_report_clipboard_end(vnc_client->recording, stream);

    guac_client* client = user->client;
    rfbClient* rfb_client = vnc_client->rfb_client;

    /* Send via VNC only if finished connecting */
    if (rfb_client == NULL)
        return 0;

#ifdef LIBVNC_CLIENT_HAS_EXTENDED_CLIPBOARD
    /*
     * Guacamole stores clipboard text as UTF-8, and the Extended Clipboard
     * carries UTF-8 by definition, so it is tried first whenever the server
     * announced it (SendClientCutTextUTF8() returns FALSE otherwise). The
     * clipboard-encoding setting describes only the classic VNC clipboard,
     * the fallback below, where text must be converted from UTF-8 to the
     * configured wire encoding. Tying the Extended Clipboard to
     * clipboard-encoding=UTF-8 would force a choice between Unicode on
     * servers that support it and correct ISO 8859-1 on servers that do not.
     *
     * Text coming back from the VNC server follows the same idea in reverse:
     * classic clipboard text is decoded using clipboard-encoding, while
     * Extended Clipboard text is already UTF-8.
     */
    if (SendClientCutTextUTF8(rfb_client, vnc_client->clipboard->buffer,
                vnc_client->clipboard->length))
        return 0;
#endif

    /* Fall back to classic clipboard with encoding conversion */
    int output_buf_size = clipboard->available;
    char* output_data = guac_mem_alloc(output_buf_size);
    if (output_data == NULL) {
        guac_client_log(client, GUAC_LOG_WARNING,
                "Clipboard conversion failed: unable to allocate output "
                "buffer.");
        return 1;
    }

    const char* input = clipboard->buffer;
    char* output = output_data;
    guac_iconv_write* writer = vnc_client->clipboard_writer;

    /* Convert clipboard contents. A zero return indicates the output buffer
     * filled before all input was consumed (truncation) due to charset
     * expansion; warn rather than silently sending truncated data. */
    if (!guac_iconv(GUAC_READ_UTF8, &input, clipboard->length,
               writer, &output, output_buf_size)) {
        guac_client_log(client, GUAC_LOG_WARNING, "VNC: Outbound clipboard "
                "data was truncated to fit the %d-byte clipboard buffer. "
                "Increase \"clipboard-buffer-size\" to transfer larger "
                "clipboard content.", output_buf_size);
    }

    SendClientCutText(rfb_client, output_data, output - output_data);

    guac_mem_free(output_data);

    return 0;
}

void guac_vnc_cut_text(rfbClient* client, const char* text, int textlen) {

    guac_client* gc = rfbClientGetClientData(client, GUAC_VNC_CLIENT_KEY);
    guac_vnc_client* vnc_client = (guac_vnc_client*) gc->data;

    /* Ignore received text if outbound clipboard transfer is disabled */
    if (vnc_client->settings->disable_copy)
        return;

    int output_buf_size = vnc_client->clipboard->available;
    char* received_data = guac_mem_alloc(output_buf_size);
    if (received_data == NULL) {
        guac_client_log(gc, GUAC_LOG_WARNING,
                "Clipboard conversion failed: unable to allocate receive "
                "buffer.");
        return;
    }

    const char* input = text;
    char* output = received_data;
    guac_iconv_read* reader = vnc_client->clipboard_reader;

    /* Convert clipboard contents. A zero return indicates the output buffer
     * filled before all input was consumed (truncation) due to charset
     * expansion; warn rather than silently delivering truncated data. */
    if (!guac_iconv(reader, &input, textlen,
               GUAC_WRITE_UTF8, &output, output_buf_size)) {
        guac_client_log(gc, GUAC_LOG_WARNING, "VNC: Inbound clipboard data "
                "was truncated to fit the %d-byte clipboard buffer. Increase "
                "\"clipboard-buffer-size\" to receive larger clipboard "
                "content.", output_buf_size);
    }

    /* Send converted data */
    guac_common_clipboard_reset(vnc_client->clipboard, "text/plain");
    guac_common_clipboard_append(vnc_client->clipboard, received_data, output - received_data);
    guac_common_clipboard_send(vnc_client->clipboard, gc);

    guac_mem_free(received_data);

}

#ifdef LIBVNC_CLIENT_HAS_EXTENDED_CLIPBOARD
void guac_vnc_cut_text_utf8(rfbClient* client, const char* text, int textlen) {

    guac_client* gc = rfbClientGetClientData(client, GUAC_VNC_CLIENT_KEY);
    guac_vnc_client* vnc_client = (guac_vnc_client*) gc->data;

    /* Ignore received text if outbound clipboard transfer is disabled */
    if (vnc_client->settings->disable_copy)
        return;

    char* received_data = guac_mem_alloc(GUAC_COMMON_CLIPBOARD_MAX_LENGTH);
    if (received_data == NULL) {
        guac_client_log(gc, GUAC_LOG_WARNING,
                "Clipboard conversion failed: unable to allocate UTF-8 "
                "receive buffer.");
        return;
    }

    /* Extended Clipboard text is NUL-terminated on the wire; the terminator
     * is not part of the clipboard contents */
    while (textlen > 0 && text[textlen - 1] == '\0')
        textlen--;

    const char* input = text;
    char* output = received_data;

    /* Extended clipboard always delivers UTF-8; iconv() here enforces
     * GUAC_COMMON_CLIPBOARD_MAX_LENGTH and replaces invalid lead bytes
     * with the Unicode replacement character (U+FFFD, ?) */
    guac_iconv(GUAC_READ_UTF8, &input, textlen,
            GUAC_WRITE_UTF8, &output, GUAC_COMMON_CLIPBOARD_MAX_LENGTH);

    /* Extended Clipboard text uses CRLF line endings; the classic path
     * delivers LF, so the same text is converted here */
    char* out = received_data;
    for (const char* in = received_data; in < output; in++) {
        if (*in == '\r' && in + 1 < output && *(in + 1) == '\n')
            continue;
        *(out++) = *in;
    }
    output = out;

    /* Send converted data */
    guac_common_clipboard_reset(vnc_client->clipboard, "text/plain");
    guac_common_clipboard_append(vnc_client->clipboard, received_data, output - received_data);
    guac_common_clipboard_send(vnc_client->clipboard, gc);

    guac_mem_free(received_data);

}
#endif
