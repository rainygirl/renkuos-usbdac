# Userspace tool build for renku-usbdac.

NAME = renku-usbdac

CXX      ?= g++
CXXFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu++17
LDFLAGS  ?=
LDLIBS   ?= -lbe -lmedia -lroot

SRCS = renku_usbdac.cpp
OBJS = $(SRCS:.cpp=.o)

.PHONY: all clean install

all: $(NAME)

$(NAME): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $(OBJS) $(LDFLAGS) $(LDLIBS)

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(NAME)

install: $(NAME)
	install -d $(DESTDIR)/boot/home/config/non-packaged/bin
	install -m 0755 $(NAME) $(DESTDIR)/boot/home/config/non-packaged/bin/$(NAME)
