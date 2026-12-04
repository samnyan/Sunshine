/**
 * @file src/console/host_manager.h
 * @brief Shared commands for the Dashboard and authenticated Console WebUI.
 */
#pragma once

#include "host_store.h"

#include <functional>

namespace console {
  /**
   * @brief Validate Remote Play settings received from the WebUI or saved profile.
   * @param value Requested quality object. Omitted fields use the native defaults.
   * @return Supported resolution, frame rate and bitrate.
   */
  remote_quality_t parse_remote_quality(const nlohmann::json &value);
  /** @brief Encode the requested quality separately from measured session parameters. */
  nlohmann::json remote_quality_json(const remote_quality_t &quality);

  /** @brief Serialize host and profile edits that validate cross-file references. */
  std::mutex &catalog_edits();
  /** @brief Access the local Remote Play adapter independently of Moonlight sessions. */
  chiaki_host_t &host_adapter();
  /** @brief Bind a provider-authorized registration to the selected saved LAN host. */
  host_operation_id_t register_psn_host(const std::string &id, std::unique_ptr<psn_account::registration_t> registration);
  /** @brief Notify the retained host session when the first Moonlight connects or the last one leaves. */
  void host_downstream(bool connected);
  /** @brief Return a safe snapshot of saved hosts, session state and optional operation progress. */
  nlohmann::json host_status(host_operation_id_t operation = 0);
  /**
   * @brief Execute a validated local management command without waiting for the remote PlayStation.
   * @param body Host management command fields.
   * @param is_current Optional check for internal profile activation, called while catalog edits are blocked.
   * @return Command result or accepted operation ID, with operation_reused set for shared connections.
   */
  nlohmann::json host_command(const nlohmann::json &body, const std::function<bool()> &is_current = {});
}  // namespace console
