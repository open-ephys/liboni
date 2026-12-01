# Examples:
# make 			// Makes all test programs
# make debug 	// Makes all test programs with debug symbols
# make profile 	// Makes all test programs and links in the gperftool's profiler

CC=cc
CFLAGS=-O3 -Wall
UNAME     :=  $(shell uname -s)

ifeq ($(UNAME), Linux)
LDFLAGS   :=  -L. -ldl
endif

ifeq ($(UNAME), Darwin)
LDFLAGS   :=  -L.
endif

.PHONY: all
all: cobs-test pool-test

.PHONY: debug
debug: CFLAGS += -DDEBUG -g3 ## Build with debug symbols
debug: all

.PHONY: profile
profile: LDFLAGS += -lprofiler ## Link in the perftools profiler
profile: all

cobs-test: cobs_test.c testfunc.c ## Make COBS test program
	@echo Making $@
	$(CC) $(CFLAGS) $^ -lm $(LDFLAGS) -o $@

pool-test: pool_test.c ../onidriverloader.c ## Make read buffer pool test program, which needs libonidriver_test
	@echo Making $@
	$(CC) $(CFLAGS) $^ -pthread $(LDFLAGS) -o $@

.PHONY: clean
clean: ## Clean build artifacts
	rm -f ./cobs-test ./pool-test

.PHONY: help
help:
	@grep -E '^[a-zA-Z_-]+:.*?## .*$$' $(MAKEFILE_LIST) | sort | awk 'BEGIN {FS = ":.*?## "}; {printf "\033[36m%-30s\033[0m %s\n", $$1, $$2}'
