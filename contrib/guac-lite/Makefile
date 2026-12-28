# Licensed to the Apache Software Foundation (ASF) under one
# or more contributor license agreements.  See the NOTICE file
# distributed with this work for additional information
# regarding copyright ownership.  The ASF licenses this file
# to you under the Apache License, Version 2.0 (the
# "License"); you may not use this file except in compliance
# with the License.  You may obtain a copy of the License at
#
#   http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing,
# software distributed under the License is distributed on an
# "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
# KIND, either express or implied.  See the License for the
# specific language governing permissions and limitations
# under the License.

CC ?= cc
PKG_CONFIG ?= pkg-config
PYTHON ?= python3
CFLAGS ?= -Os
PACKAGES = libwebsockets json-c openssl sqlite3
LITE_CFLAGS = -std=c17 -Wall -Wextra -Wpedantic -pthread $(EXTRA_CFLAGS)
LITE_CPPFLAGS = $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LITE_LIBS = $(shell $(PKG_CONFIG) --libs $(PACKAGES)) -pthread
TARGET = guac-lite
SRC = src/guac-lite.c src/db-sqlite.c

.PHONY: all api-check check clean db-check dependencies quick-check session-check

all: $(TARGET)

dependencies:
	@$(PKG_CONFIG) --print-errors --exists $(PACKAGES)

$(TARGET) quick-check session-check db-check: | dependencies

$(TARGET): $(SRC) src/db.h Makefile
	$(CC) $(LITE_CPPFLAGS) $(CPPFLAGS) $(LITE_CFLAGS) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(EXTRA_LDFLAGS) $(LITE_LIBS) $(LDLIBS)

check: $(TARGET) quick-check session-check api-check db-check

api-check: $(TARGET)
	$(PYTHON) tests/api_regression.py ./$(TARGET)

db-check:
	$(CC) $(LITE_CPPFLAGS) $(CPPFLAGS) $(LITE_CFLAGS) $(CFLAGS) -o ./guac-lite-db-test tests/db-results.c $(LDFLAGS) $(EXTRA_LDFLAGS) $(LITE_LIBS) $(LDLIBS)
	./guac-lite-db-test

quick-check:
	$(CC) $(LITE_CPPFLAGS) $(CPPFLAGS) $(LITE_CFLAGS) $(CFLAGS) -o ./guac-lite-quickconnect-test tests/quickconnect.c src/db-sqlite.c $(LDFLAGS) $(EXTRA_LDFLAGS) $(LITE_LIBS) $(LDLIBS)
	./guac-lite-quickconnect-test

session-check: $(TARGET)
	$(CC) $(LITE_CPPFLAGS) $(CPPFLAGS) $(LITE_CFLAGS) $(CFLAGS) -o ./guac-lite-session-test tests/session-lifecycle.c src/db-sqlite.c $(LDFLAGS) $(EXTRA_LDFLAGS) $(LITE_LIBS) $(LDLIBS)
	./guac-lite-session-test
	$(PYTHON) tests/session_lifecycle.py ./$(TARGET)

clean:
	$(RM) $(TARGET) guac-lite-db-test guac-lite-quickconnect-test guac-lite-session-test
