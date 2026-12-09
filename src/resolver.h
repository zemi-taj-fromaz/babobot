#pragma once

// DNS without blocking the event loop.
//
// getaddrinfo() is a blocking call that can take seconds when a DNS server
// is slow. It runs here on a small helper thread; the result is handed back
// to the reactor thread with Reactor::post(), so the loop never waits.
// The helper thread never touches the log or any connection.

#include "reactor.h"

#include <sys/socket.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace babo {

struct Address {
    sockaddr_storage sa{};
    socklen_t len = 0;
    std::string text;  // numeric form for the log, e.g. "3.167.19.57"
};

class Resolver {
public:
    struct Result {
        std::vector<Address> addrs;  // in the order getaddrinfo returned them
        std::string error;           // set when addrs is empty
    };
    using Callback = std::function<void(Result)>;

    explicit Resolver(Reactor& reactor);
    ~Resolver();
    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    // `cb` runs later on the reactor thread.
    void resolve(std::string host, uint16_t port, Callback cb);

private:
    struct Job {
        std::string host;
        uint16_t port;
        Callback cb;
    };
    void run();

    Reactor& reactor_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace babo
