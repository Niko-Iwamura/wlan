# Wi-Fi Report Atlas — native GTK3 WLAN log analyzer
#
# Build:  make                 (produces ./wifi-report-atlas)
# Test:   make test            (model + db tests, needs TEST_LOG_DIR with real logs)
# Clean:  make clean
#
# Override the log dir used by the tests:
#   make test TEST_LOG_DIR=/path/to/logs

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Wno-deprecated-declarations
PKGS     = gtk+-3.0 json-glib-1.0 libarchive sqlite3 libcurl
CFLAGS  += $(shell pkg-config --cflags $(PKGS))
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lm

BIN   = wifi-report-atlas
TEST  = model_test
DBTEST = db_test
OUITEST = oui_test
MAPTEST = map_test
GEOTEST = geo_test
SRCS  = src/main.c src/model.c src/db.c src/mapview.c src/geo.c
HDRS  = src/model.h src/db.h src/oui_table.h src/mapview.h src/geo.h
TEST_LOG_DIR ?= ../wlan/logs

.PHONY: all test test-db test-oui test-map test-geo update-oui clean

all: $(BIN)

$(BIN): $(SRCS) $(HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ $(SRCS) $(LDLIBS)

$(TEST): tests/model_test.c src/model.c $(HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/model_test.c src/model.c \
	  $(shell pkg-config --libs json-glib-1.0 libarchive) -lm

$(DBTEST): tests/db_test.c src/model.c src/db.c $(HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/db_test.c src/model.c src/db.c \
	  $(shell pkg-config --libs json-glib-1.0 libarchive sqlite3) -lm

test: $(TEST) $(DBTEST)
	./$(TEST) $(TEST_LOG_DIR)
	./$(DBTEST) $(TEST_LOG_DIR)

# Deterministic SQLite tests; no external capture logs required.
test-db: $(DBTEST)
	./$(DBTEST)

$(OUITEST): tests/oui_test.c src/model.c $(HDRS)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/oui_test.c src/model.c \
	  $(shell pkg-config --libs json-glib-1.0 libarchive) -lm

$(MAPTEST): tests/map_test.c src/mapview.c src/mapview.h src/geo.c src/geo.h
	$(CC) $(CFLAGS) -Isrc -o $@ tests/map_test.c src/mapview.c src/geo.c \
	  $(shell pkg-config --libs $(PKGS)) -lm

# Deterministic projection tests; no external capture logs required.
test-map: $(MAPTEST)
	./$(MAPTEST)

$(GEOTEST): tests/geo_test.c src/geo.c src/geo.h
	$(CC) $(CFLAGS) -Isrc -o $@ tests/geo_test.c src/geo.c \
	  $(shell pkg-config --libs glib-2.0) -lm

# Deterministic tests: settings file, point clustering, router localization
# and path-loss learning on a synthetic world with known router positions.
test-geo: $(GEOTEST)
	./$(GEOTEST)

test-oui: $(OUITEST)
	./$(OUITEST)

clean:
	rm -f $(BIN) $(TEST) $(DBTEST) $(OUITEST) $(MAPTEST) $(GEOTEST)

# Refresh the bundled IEEE MA-L / MA-M / MA-S / IAB registrant table.
update-oui:
	python3 scripts/update_oui.py
