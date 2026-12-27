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
