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

CC ?= gcc
CFLAGS := $(filter-out -O% -g -g%,$(CFLAGS)) \
	-Os -flto -ffunction-sections -fdata-sections \
	-fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables \
	-DNDEBUG -pipe -std=c17 -Wall -Wextra -Wpedantic $(EXTRA_CFLAGS)
PACKAGES = libwebsockets json-c openssl sqlite3
CPPFLAGS += $(shell pkg-config --cflags $(PACKAGES))
LDFLAGS := $(filter-out -g -g%,$(LDFLAGS)) \
	-flto -Wl,--gc-sections -Wl,--strip-all $(EXTRA_LDFLAGS)
LDLIBS += $(shell pkg-config --libs $(PACKAGES)) -pthread

PREFIX ?= /usr/local
TARGET = guac-lite
SRC = src/guac-lite.c src/db-sqlite.c

.PHONY: all check quick-check session-check api-check db-check

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS)

check: $(TARGET) quick-check session-check api-check db-check

api-check: $(TARGET)
	python3 tests/api_regression.py ./$(TARGET)

db-check:
	$(CC) $(CFLAGS) $(CPPFLAGS) -o ./guac-lite-db-test tests/db-results.c $(LDFLAGS) $(LDLIBS)
	./guac-lite-db-test

quick-check:
	$(CC) $(CFLAGS) $(CPPFLAGS) -o ./guac-lite-quickconnect-test tests/quickconnect.c src/db-sqlite.c $(LDFLAGS) $(LDLIBS)
	./guac-lite-quickconnect-test

session-check: $(TARGET)
	$(CC) $(CFLAGS) $(CPPFLAGS) -o ./guac-lite-session-test tests/session-lifecycle.c src/db-sqlite.c $(LDFLAGS) $(LDLIBS)
	./guac-lite-session-test
	python3 tests/session_lifecycle.py ./$(TARGET)
