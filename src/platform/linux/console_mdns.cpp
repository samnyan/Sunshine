/**
 * @file src/platform/linux/console_mdns.cpp
 * @brief Publish the Moonlight discovery record from headless Linux hosts without a system D-Bus.
 */
#include "console.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/network.h"
#include "src/nvhttp.h"

#include <avahi-common/alternative.h>
#include <avahi-common/error.h>
#include <avahi-common/malloc.h>
#include <avahi-common/simple-watch.h>
#include <avahi-core/core.h>
#include <avahi-core/publish.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <thread>

namespace platf::console {
  namespace {
    /** @brief Limit advertisements to interfaces on which Sunshine accepts connections. */
    bool select_interfaces(AvahiServerConfig &options) {
      const auto family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
      options.use_ipv6 = family == net::BOTH;
      const auto &bound = config::sunshine.bind_address;
      if (bound.empty() || bound == "0.0.0.0" || bound == "::") {
        return true;
      }
      AvahiAddress wanted;
      ifaddrs *addresses = nullptr;
      if (!avahi_address_parse(bound.c_str(), AVAHI_PROTO_UNSPEC, &wanted) || getifaddrs(&addresses) < 0) {
        return false;
      }
      const auto cleanup = util::fail_guard([&]() {
        freeifaddrs(addresses);
      });
      for (auto *it = addresses; it; it = it->ifa_next) {
        if (!it->ifa_addr || !(it->ifa_flags & IFF_MULTICAST)) {
          continue;
        }
        const auto af = it->ifa_addr->sa_family;
        AvahiAddress local;
        if (af == AF_INET) {
          local.proto = AVAHI_PROTO_INET;
          local.data.ipv4.address = reinterpret_cast<sockaddr_in *>(it->ifa_addr)->sin_addr.s_addr;
        } else if (af == AF_INET6) {
          local.proto = AVAHI_PROTO_INET6;
          std::memcpy(local.data.ipv6.address, &reinterpret_cast<sockaddr_in6 *>(it->ifa_addr)->sin6_addr, sizeof(local.data.ipv6.address));
        } else {
          continue;
        }
        if (local.proto == wanted.proto && !avahi_address_cmp(&local, &wanted)) {
          options.allow_interfaces = avahi_string_list_add(options.allow_interfaces, it->ifa_name);
          options.use_ipv4 = af == AF_INET;
          options.use_ipv6 = af == AF_INET6;
          return options.allow_interfaces != nullptr;
        }
      }
      return false;
    }

    /** @brief Own one DNS-SD responder and stop its event loop before destroying the server. */
    struct publisher_t final: deinit_t {
      util::safe_ptr<AvahiSimplePoll, avahi_simple_poll_free> poll {avahi_simple_poll_new()};  ///< Network event loop.
      util::safe_ptr<AvahiServer, avahi_server_free> server;  ///< Owns the service group.
      AvahiSEntryGroup *group {};  ///< GameStream record in the current server.
      std::jthread worker;  ///< Joined before Avahi frees any networking state.

      /** @brief Probe a unique hostname and service name after a multicast collision. */
      static void rename(AvahiServer *server) {
        std::unique_ptr<char, decltype(&avahi_free)> name {avahi_alternative_host_name(avahi_server_get_host_name(server)), avahi_free};
        if (name) {
          avahi_server_set_host_name(server, name.get());
        }
      }

      /** @brief Report the outcome of publishing the service record. */
      static void group_changed(AvahiServer *server, AvahiSEntryGroup *, AvahiEntryGroupState state, void *) {
        if (state == AVAHI_ENTRY_GROUP_COLLISION) {
          rename(server);
        } else if (state == AVAHI_ENTRY_GROUP_ESTABLISHED) {
          BOOST_LOG(info) << "Published Moonlight mDNS service on " << avahi_server_get_host_name_fqdn(server);
        } else if (state == AVAHI_ENTRY_GROUP_FAILURE) {
          BOOST_LOG(warning) << "Moonlight mDNS service: " << avahi_strerror(avahi_server_errno(server));
        }
      }

      /** @brief Publish the configured GameStream HTTP port once the hostname is established. */
      static void server_changed(AvahiServer *server, AvahiServerState state, void *data) {
        auto &self = *static_cast<publisher_t *>(data);
        if (state == AVAHI_SERVER_RUNNING) {
          if (!self.group) {
            self.group = avahi_s_entry_group_new(server, group_changed, data);
          }
          if (self.group && avahi_s_entry_group_is_empty(self.group)) {
            auto result = avahi_server_add_service(server, self.group, AVAHI_IF_UNSPEC, AVAHI_PROTO_UNSPEC, AvahiPublishFlags(0), avahi_server_get_host_name(server), SERVICE_TYPE, nullptr, nullptr, net::map_port(nvhttp::PORT_HTTP), nullptr);
            if (result == AVAHI_OK) {
              result = avahi_s_entry_group_commit(self.group);
            }
            if (result == AVAHI_ERR_COLLISION) {
              rename(server);
            } else if (result < 0) {
              BOOST_LOG(warning) << "Cannot publish Moonlight mDNS service: " << avahi_strerror(result);
            }
          }
        } else if (state == AVAHI_SERVER_REGISTERING || state == AVAHI_SERVER_COLLISION) {
          if (self.group) {
            avahi_s_entry_group_reset(self.group);
          }
          if (state == AVAHI_SERVER_COLLISION) {
            rename(server);
          }
        } else if (state == AVAHI_SERVER_FAILURE) {
          BOOST_LOG(warning) << "Moonlight mDNS server: " << avahi_strerror(avahi_server_errno(server));
        }
      }
    };
  }  // namespace

  std::unique_ptr<deinit_t> publish_mdns() {
    auto publisher = std::make_unique<publisher_t>();
    AvahiServerConfig options;
    avahi_server_config_init(&options);
    const auto cleanup = util::fail_guard([&]() {
      avahi_server_config_free(&options);
    });
    if (!publisher->poll || !select_interfaces(options)) {
      BOOST_LOG(warning) << "No multicast interface available for Moonlight discovery";
      return nullptr;
    }
    const auto name = net::mdns_instance_name(config::nvhttp.sunshine_name);
    avahi_free(options.host_name);
    options.host_name = avahi_strdup(name.c_str());
    options.publish_workstation = 0;
    options.publish_hinfo = 0;
    options.enable_wide_area = 0;
    int error;
    publisher->server.reset(avahi_server_new(avahi_simple_poll_get(publisher->poll.get()), &options, publisher_t::server_changed, publisher.get(), &error));
    if (!publisher->server) {
      BOOST_LOG(warning) << "Could not start Moonlight mDNS responder: " << avahi_strerror(error);
      return nullptr;
    }
    publisher->worker = std::jthread([poll = publisher->poll.get()](std::stop_token stop) {
      platf::set_thread_name("publish::console");
      while (!stop.stop_requested() && avahi_simple_poll_iterate(poll, 250) == 0) {
      }
    });
    return publisher;
  }
}  // namespace platf::console
