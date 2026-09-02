#pragma once
// Client-side RPC channel management, driven by service discovery.
//   ServiceChannel -- every live channel for ONE service, plus round-robin
//                     selection across them (this is client-side load
//                     balancing: no proxy in the middle).
//   ServiceManager -- all services the caller cares about; its
//                     onServiceOnline/onServiceOffline hooks are what
//                     Discovery's callbacks drive.
//
// Threading: Discovery invokes the online/offline callbacks on the etcd
// client's background thread, while business threads call choose() at the same
// time. Every access to the shared maps is therefore mutex protected.
#include <brpc/channel.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "logger.hpp"

namespace chat_im {

class ServiceChannel {
public:
    using ptr = std::shared_ptr<ServiceChannel>;
    using ChannelPtr = std::shared_ptr<brpc::Channel>;

    explicit ServiceChannel(const std::string &name) : _service_name(name), _index(0) {}

    // A new instance of this service came online.
    void append(const std::string &host) {
        auto channel = std::make_shared<brpc::Channel>();
        brpc::ChannelOptions options;
        options.connect_timeout_ms = 1000;
        options.timeout_ms = 10000;
        options.max_retry = 3;
        options.protocol = "baidu_std";
        if (channel->Init(host.c_str(), &options) != 0) {
            LOG_ERROR("failed to initialize a channel to {} ({})", host, _service_name);
            return;
        }
        std::unique_lock<std::mutex> lock(_mutex);
        _hosts.insert({host, channel});
        _channels.push_back(channel);
        LOG_DEBUG("channel added: {} -> {} (total {})", _service_name, host, _channels.size());
    }

    // An instance went offline: drop its channel so it stops being selected.
    void remove(const std::string &host) {
        std::unique_lock<std::mutex> lock(_mutex);
        auto it = _hosts.find(host);
        if (it == _hosts.end()) {
            LOG_WARN("removing unknown host {} from {}", host, _service_name);
            return;
        }
        for (auto vit = _channels.begin(); vit != _channels.end(); ++vit) {
            if (*vit == it->second) {
                _channels.erase(vit);
                break;
            }
        }
        _hosts.erase(it);
        LOG_DEBUG("channel removed: {} -> {} (total {})", _service_name, host, _channels.size());
    }

    // Round-robin pick. Returns an empty pointer when no instance is available,
    // which callers must handle rather than dereference.
    ChannelPtr choose() {
        std::unique_lock<std::mutex> lock(_mutex);
        if (_channels.empty()) {
            LOG_ERROR("no available instance for service {}", _service_name);
            return ChannelPtr();
        }
        const size_t idx = static_cast<size_t>(_index++) % _channels.size();
        return _channels[idx];
    }

    size_t size() {
        std::unique_lock<std::mutex> lock(_mutex);
        return _channels.size();
    }

private:
    std::mutex _mutex;
    int32_t _index;                  // round-robin cursor
    std::string _service_name;
    std::vector<ChannelPtr> _channels;                    // for selection
    std::unordered_map<std::string, ChannelPtr> _hosts;   // host -> channel, for removal
};

class ServiceManager {
public:
    using ptr = std::shared_ptr<ServiceManager>;

    // Declare interest in a service. Only declared services get channels built;
    // a caller has no reason to hold connections to services it never invokes.
    void declared(const std::string &service_name) {
        std::unique_lock<std::mutex> lock(_mutex);
        _follow_services.insert(service_name);
    }

    ServiceChannel::ChannelPtr choose(const std::string &service_name) {
        std::unique_lock<std::mutex> lock(_mutex);
        auto sit = _services.find(service_name);
        if (sit == _services.end()) {
            LOG_ERROR("service {} has not been discovered yet", service_name);
            return ServiceChannel::ChannelPtr();
        }
        return sit->second->choose();
    }

    // Called by Discovery when an instance key is added.
    // `instance_name` looks like /service/file_service/instance-1.
    void onServiceOnline(const std::string &instance_name, const std::string &host) {
        const std::string service_name = _serviceNameOf(instance_name);
        ServiceChannel::ptr service;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            if (_follow_services.count(service_name) == 0) {
                LOG_DEBUG("ignoring undeclared service {}", service_name);
                return;
            }
            auto sit = _services.find(service_name);
            if (sit == _services.end()) {
                service = std::make_shared<ServiceChannel>(service_name);
                _services.insert({service_name, service});
            } else {
                service = sit->second;
            }
        }
        // Init() does network work; keep it outside the manager lock.
        service->append(host);
        LOG_INFO("service instance online: {} - {}", instance_name, host);
    }

    // Called by Discovery when an instance key is deleted (or its lease expired).
    void onServiceOffline(const std::string &instance_name, const std::string &host) {
        const std::string service_name = _serviceNameOf(instance_name);
        ServiceChannel::ptr service;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            if (_follow_services.count(service_name) == 0) return;
            auto sit = _services.find(service_name);
            if (sit == _services.end()) {
                LOG_WARN("offline event for unknown service {}", service_name);
                return;
            }
            service = sit->second;
        }
        service->remove(host);
        LOG_INFO("service instance offline: {} - {}", instance_name, host);
    }

private:
    // /service/file_service/instance-1  ->  /service/file_service
    static std::string _serviceNameOf(const std::string &instance_name) {
        const auto pos = instance_name.find_last_of('/');
        if (pos == std::string::npos) return instance_name;
        return instance_name.substr(0, pos);
    }

    std::mutex _mutex;
    std::unordered_set<std::string> _follow_services;
    std::unordered_map<std::string, ServiceChannel::ptr> _services;
};

}  // namespace chat_im
