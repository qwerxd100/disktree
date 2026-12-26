CXXFLAGS ?= -O2 -Wall -Wextra
override CXXFLAGS += -std=c++20 -pthread
BINDIR ?= $(HOME)/.local/bin

disktree: disktree.cpp
	$(CXX) $(CXXFLAGS) -o $@ $< -lncursesw

test: test.cpp disktree.cpp
	$(CXX) $(CXXFLAGS) -o disktree-test test.cpp -lncursesw
	./disktree-test

install: disktree
	install -Dm755 disktree $(BINDIR)/disktree

.PHONY: test install
