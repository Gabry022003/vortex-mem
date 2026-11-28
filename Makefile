CC = gcc
CXX = g++
CFLAGS = -Wall -Wextra -O2 -g -fPIC -fno-omit-frame-pointer -D_GNU_SOURCE -Iinclude
CXXFLAGS = -Wall -Wextra -O2 -g -fPIC -fno-omit-frame-pointer -D_GNU_SOURCE -std=c++17 -Iinclude
LDFLAGS = -shared -ldl -lpthread

SRC_DIR = src
BIN_DIR = bin
TEST_DIR = tests

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib
INCDIR ?= $(PREFIX)/include
DATADIR ?= $(PREFIX)/share/vortex

SRCS_C = $(SRC_DIR)/preload.c $(SRC_DIR)/bootstrap.c $(SRC_DIR)/tracker.c $(SRC_DIR)/stacktrace.c $(SRC_DIR)/report.c $(SRC_DIR)/analyzer.c $(SRC_DIR)/guard.c
SRCS_CXX = $(SRC_DIR)/preload_cpp.cpp
OBJS = $(SRCS_C:.c=.o) $(SRCS_CXX:.cpp=.o)
LIB = $(BIN_DIR)/libvortex.so

TEST_SRC = $(TEST_DIR)/test_leaks.c
TEST_BIN = $(BIN_DIR)/test_leaks

GOD_MODE_SRC = $(TEST_DIR)/test_mode.c
GOD_MODE_BIN = $(BIN_DIR)/test_mode

SERVER_SRC = $(SRC_DIR)/server.c
SERVER_BIN = $(BIN_DIR)/vortex_server

MULTITHREAD_SRC = $(TEST_DIR)/test_multithread.c
MULTITHREAD_BIN = $(BIN_DIR)/test_multithread

BENCHMARK_SRC = $(TEST_DIR)/benchmark.c
BENCHMARK_BIN = $(BIN_DIR)/benchmark

TEST_CPP_SRC = $(TEST_DIR)/test_cpp.cpp
TEST_CPP_BIN = $(BIN_DIR)/test_cpp

ROBUSTNESS_SRC = $(TEST_DIR)/test_robustness.c
ROBUSTNESS_BIN = $(BIN_DIR)/test_robustness

GENERAL_TEST_SRC = $(TEST_DIR)/test_vortex.c
GENERAL_TEST_BIN = $(BIN_DIR)/test_vortex

REGRESS_SRC = $(TEST_DIR)/test_regress.c
REGRESS_BIN = $(BIN_DIR)/test_regress

BENCH_WORKLOAD_SRC = $(TEST_DIR)/bench_workload.c
BENCH_WORKLOAD_BIN = $(BIN_DIR)/bench_workload

DEMO_SRC = examples/demo_app.c
DEMO_BIN = $(BIN_DIR)/demo_app

all: $(LIB) $(TEST_BIN) $(GOD_MODE_BIN) $(SERVER_BIN) $(MULTITHREAD_BIN) $(BENCHMARK_BIN) $(TEST_CPP_BIN) $(ROBUSTNESS_BIN) $(GENERAL_TEST_BIN) $(REGRESS_BIN) $(BENCH_WORKLOAD_BIN) $(DEMO_BIN)

$(LIB): $(OBJS)
	@mkdir -p $(BIN_DIR)
	$(CXX) $(OBJS) -o $@ $(LDFLAGS)

$(TEST_BIN): $(TEST_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@

$(GOD_MODE_BIN): $(GOD_MODE_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@

$(SERVER_BIN): $(SERVER_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) $< -o $@ -lpthread

$(MULTITHREAD_BIN): $(MULTITHREAD_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@ -lpthread

$(BENCHMARK_BIN): $(BENCHMARK_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@ -lpthread

$(TEST_CPP_BIN): $(TEST_CPP_SRC)
	@mkdir -p $(BIN_DIR)
	$(CXX) $(CXXFLAGS) -rdynamic $< -o $@

$(ROBUSTNESS_BIN): $(ROBUSTNESS_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@

$(GENERAL_TEST_BIN): $(GENERAL_TEST_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@ -lpthread

$(REGRESS_BIN): $(REGRESS_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) $(CFLAGS) -rdynamic $< -o $@ -lpthread

$(BENCH_WORKLOAD_BIN): $(BENCH_WORKLOAD_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) -O2 -g -fno-omit-frame-pointer $< -o $@

$(DEMO_BIN): $(DEMO_SRC)
	@mkdir -p $(BIN_DIR)
	$(CC) -O0 -g -fno-omit-frame-pointer -rdynamic $< -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

RUNNER_SRC = $(TEST_DIR)/run_tests.c
RUNNER_BIN = $(BIN_DIR)/run_tests

test: all
	@echo "Compiling and running C Test Suite Runner..."
	$(CC) $(CFLAGS) $(RUNNER_SRC) -o $(RUNNER_BIN)
	./$(RUNNER_BIN)

# Measures Vortex's real overhead for different allocation rates (see README "Performance")
bench: all
	tests/bench_overhead.sh

bench-compare: all
	tests/bench_compare.sh

# Runs the example program with all detectors on and writes vortex_report_demo.json
demo: all
	VORTEX_RED_ZONES=1 VORTEX_QUARANTINE=1 VORTEX_OUTPUT=vortex_report_demo.json LD_PRELOAD=./$(LIB) ./$(DEMO_BIN)

demo-guard: all
	VORTEX_GUARD=1 VORTEX_OUTPUT=vortex_report_demo_guard.json LD_PRELOAD=./$(LIB) ./$(DEMO_BIN)

install: $(LIB) $(SERVER_BIN)
	install -d $(DESTDIR)$(BINDIR)
	install -d $(DESTDIR)$(LIBDIR)
	install -d $(DESTDIR)$(INCDIR)
	install -d $(DESTDIR)$(DATADIR)
	install -m 755 $(LIB) $(DESTDIR)$(LIBDIR)/libvortex.so
	install -m 755 $(SERVER_BIN) $(DESTDIR)$(BINDIR)/vortex_server
	install -m 755 vortex $(DESTDIR)$(BINDIR)/vortex
	install -m 644 include/vortex.h $(DESTDIR)$(INCDIR)/vortex.h
	rm -rf $(DESTDIR)$(DATADIR)/frontend_dist
	cp -r frontend/dist $(DESTDIR)$(DATADIR)/frontend_dist 2>/dev/null || true

uninstall:
	rm -f $(DESTDIR)$(LIBDIR)/libvortex.so
	rm -f $(DESTDIR)$(BINDIR)/vortex_server
	rm -f $(DESTDIR)$(BINDIR)/vortex
	rm -f $(DESTDIR)$(INCDIR)/vortex.h
	rm -rf $(DESTDIR)$(DATADIR)

clean:
	rm -f $(OBJS) $(LIB) $(TEST_BIN) $(GOD_MODE_BIN) $(SERVER_BIN) $(MULTITHREAD_BIN) $(BENCHMARK_BIN) $(TEST_CPP_BIN) $(ROBUSTNESS_BIN) $(GENERAL_TEST_BIN) $(REGRESS_BIN) $(BENCH_WORKLOAD_BIN) $(DEMO_BIN) $(RUNNER_BIN) vortex_report*.json test_report*.json test_report*.sarif *.sarif test_suppress.txt

.PHONY: all test bench bench-compare demo demo-guard clean install uninstall
