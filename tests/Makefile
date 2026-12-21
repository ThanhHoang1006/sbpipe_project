ifeq ($(origin CC),default)
CC := aarch64-linux-gnu-gcc
endif
CFLAGS := -O2 -Wall -Wextra -Werror -pthread

TARGETS := test_sbpipe stress_sbpipe

all: $(TARGETS)

test_sbpipe: test_sbpipe.c
	$(CC) $(CFLAGS) $< -o $@

stress_sbpipe: stress_sbpipe.c
	$(CC) $(CFLAGS) $< -o $@

deploy: all
	scp -P 2222 $(TARGETS) run_tests.sh student@localhost:~/

clean:
	rm -f $(TARGETS)
