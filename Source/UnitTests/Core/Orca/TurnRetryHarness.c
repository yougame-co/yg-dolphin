// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#include <string.h>

#include "agent.h"

// Build the real checklist without starting a socket or sending to the synthetic addresses.
// Return the number of relay checks, or -1 if the direct check is missing or setup failed.
int OrcaTestTurnChecks(const char* relay, const char* peer, int relay_first)
{
  juice_agent_t agent = {0};
  agent_stun_entry_t* allocation = &agent.entries[agent.entries_count++];
  allocation->type = AGENT_STUN_ENTRY_TYPE_RELAY;
  if (addr_resolve(relay, "5000", SOCK_DGRAM, &allocation->relayed, 1) != 1)
    return -1;
  if (relay_first && agent_add_local_relayed_candidate(&agent, &allocation->relayed))
    return -1;

  ice_candidate_t* remote = &agent.remote.candidates[agent.remote.candidates_count++];
  remote->type = ICE_CANDIDATE_TYPE_HOST;
  remote->component = 1;
  remote->transport = ICE_CANDIDATE_TRANSPORT_UDP;
  if (addr_resolve(peer, "6000", SOCK_DGRAM, &remote->resolved, 1) != 1 ||
      agent_add_candidate_pairs_for_remote(&agent, remote))
    return -1;
  if (!relay_first && agent_add_local_relayed_candidate(&agent, &allocation->relayed))
    return -1;

  if (agent.entries_count < 2 || agent.entries[1].relay_entry || !agent.entries[1].pair ||
      agent.entries[1].pair->remote != remote)
    return -1;
  return agent.entries_count - 2;
}

// The C STUN API has parameter names that are C++ keywords.
int OrcaTestTurnStaleNonceReply(void* data, int size, void* reply, int capacity)
{
  stun_message_t request = {0};
  if (stun_read(data, size, &request) < 0)
    return -1;
  if (request.msg_method != STUN_METHOD_ALLOCATE || !request.has_integrity)
    return 0;
  stun_message_t response = {0};
  response.msg_class = STUN_CLASS_RESP_ERROR;
  response.msg_method = STUN_METHOD_ALLOCATE;
  response.error_code = 438;
  memcpy(response.transaction_id, request.transaction_id, STUN_TRANSACTION_ID_SIZE);
  response.credentials = request.credentials;
  response.credentials.password_algorithm = STUN_PASSWORD_ALGORITHM_UNSET;
  return stun_write(reply, capacity, &response, NULL);
}
