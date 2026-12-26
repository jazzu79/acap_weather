APP_NAME = acap_weather
APP_VERSION := $(shell tr -d '[:space:]' < VERSION 2>/dev/null || echo 1.0.1)
SRCS = main.c weather.c
OBJS = $(SRCS:.c=.o)

PKGS = axoverlay axparameter cairo libcurl jansson glib-2.0

CC ?= gcc
CFLAGS += -O2 -Wall -Wextra -std=gnu11 -DAPP_VERSION=\"$(APP_VERSION)\" $(shell pkg-config --cflags $(PKGS))
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lm -pthread

.PHONY: all clean bump

all: $(APP_NAME)

$(APP_NAME): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

%.o: %.c weather.h VERSION
	$(CC) $(CFLAGS) -c -o $@ $<

bump:
	./bump_version.sh

clean:
	rm -f $(APP_NAME) $(OBJS)
