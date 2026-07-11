CXX := g++
CXXFLAGS := -std=c++17 -Wall -Wextra -Wpedantic -pthread

.PHONY: all server client clean
all: server client

server: multi_server.cc
	$(CXX) $(CXXFLAGS) $< -o $@

client: chat_client.cc
	$(CXX) $(CXXFLAGS) $< -o $@

clean:
	rm -f server client
