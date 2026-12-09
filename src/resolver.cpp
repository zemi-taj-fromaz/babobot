#include "resolver.h"

#include <netdb.h>

#include <cstring>

namespace babo {

Resolver::Resolver(Reactor& reactor) : reactor_(reactor), thread_([this] { run(); }) {}

Resolver::~Resolver() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        stop_ = true;
    }
    cv_.notify_one();
    thread_.join();  // may wait for a getaddrinfo() in progress
}

void Resolver::resolve(std::string host, uint16_t port, Callback cb) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        jobs_.push_back(Job{std::move(host), port, std::move(cb)});
    }
    cv_.notify_one();
}

void Resolver::run() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(mu_);
            cv_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }

        Result result;
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        const std::string port = std::to_string(job.port);
        if (int rc = getaddrinfo(job.host.c_str(), port.c_str(), &hints, &res); rc != 0) {
            result.error = gai_strerror(rc);
        } else {
            for (addrinfo* ai = res; ai; ai = ai->ai_next) {
                Address a;
                std::memcpy(&a.sa, ai->ai_addr, ai->ai_addrlen);
                a.len = ai->ai_addrlen;
                char text[NI_MAXHOST] = "?";
                getnameinfo(ai->ai_addr, ai->ai_addrlen, text, sizeof text, nullptr, 0, NI_NUMERICHOST);
                a.text = text;
                result.addrs.push_back(std::move(a));
            }
            freeaddrinfo(res);
            if (result.addrs.empty()) result.error = "no addresses";
        }

        reactor_.post([cb = std::move(job.cb), result = std::move(result)]() mutable { cb(std::move(result)); });
    }
}

}  // namespace babo
