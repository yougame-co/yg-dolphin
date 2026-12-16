# YouGame's patch to libjuice 1.7.4 (MPL-2.0), applied to a copy of the pinned source at configure
# time (never to the vendored archive). Every edit must match its anchor exactly once, or the
# configure fails: a libjuice upgrade has to revisit this file. The patched files ship in the
# installer's licenses folder (MPL-2.0 section 3.2), see CMakeLists.txt.
#
#   relay_only  The agent never uses its own socket for a peer: no host-socket candidate pair is
#               formed, so every check, answer and datagram goes through a local TURN relayed
#               candidate, and a peer's STUN Binding that arrives directly (not through the TURN
#               server) is dropped before it can create a peer-reflexive candidate. A peer that
#               lies about a candidate's type therefore still only ever sees the TURN server's
#               address. (NATIVE_NET_DIRECT.md, relay-only in both directions.)
#   ice_role    The control plane fixes the ICE role (lower player id controls), so two agents
#               that both gather before either has the other's description do not both start as
#               controlling and spend a round on a 487 role conflict.
#   turn_deallocate  Destroying an agent sends its TURN server a Refresh with lifetime 0 for every
#               allocation it may hold, so the server frees it at once. The helper binds each link
#               slot to a fixed port (the Linux jail allows three), so a re-match link in the same
#               slot comes from the same 5-tuple; without this the old allocation lives up to
#               10 minutes and every new Allocate gets 437 Allocation Mismatch.

function(yg_patch_once file anchor replacement)
  file(READ "${file}" text)
  string(FIND "${text}" "${anchor}" first)
  if(first EQUAL -1)
    message(FATAL_ERROR "libjuice patch: anchor not found in ${file}")
  endif()
  string(LENGTH "${anchor}" anchor_length)
  math(EXPR after "${first} + ${anchor_length}")
  string(SUBSTRING "${text}" ${after} -1 rest)
  string(FIND "${rest}" "${anchor}" second)
  if(NOT second EQUAL -1)
    message(FATAL_ERROR "libjuice patch: anchor is not unique in ${file}")
  endif()
  string(REPLACE "${anchor}" "${replacement}" text "${text}")
  file(WRITE "${file}" "${text}")
endfunction()

function(yg_patch_libjuice dir)
  # Drop one oversized datagram, keep the connection (including the fairness boundary).
  yg_patch_once("${dir}/src/conn_poll.c" [=[			if ((ret = conn_poll_recv_udp(conn_impl->udp_sock, buffer, BUFFER_SIZE,
							&src)) <= 0) {
				break;
			}]=] [=[			ret = conn_poll_recv_udp(conn_impl->udp_sock, buffer, BUFFER_SIZE, &src);
			if (ret == -SEMSGSIZE)
				continue; // YouGame: drop one oversized datagram, keep the connection
			if (ret <= 0)
				break;]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		if (ret > 0) {
			// There are more datagrams but we need to give other sockets a turn
			JLOG_VERBOSE("Fairness limit reached, will continue on next poll");
		} else if (ret == -SEAGAIN || ret == -SEWOULDBLOCK) {
			JLOG_VERBOSE("No more datagrams to receive");]=] [=[		if (ret > 0 || ret == -SEMSGSIZE) {
			// There are more datagrams but we need to give other sockets a turn
			JLOG_VERBOSE("Fairness limit reached, will continue on next poll");
		} else if (ret == -SEAGAIN || ret == -SEWOULDBLOCK) {
			JLOG_VERBOSE("No more datagrams to receive");]=])
  foreach(mode thread mux)
    # Preserve the receive error so the processing loop can drop one oversized datagram, keep the connection.
    yg_patch_once("${dir}/src/conn_${mode}.c" [=[		JLOG_ERROR("recvfrom failed, errno=%d", sockerrno);
		return -1;]=] [=[		int error = sockerrno;
		if (error == SEMSGSIZE)
			return -SEMSGSIZE; // YouGame: drop one oversized datagram, keep the connection
		JLOG_ERROR("recvfrom failed, errno=%d", error);
		return -1;]=])
  endforeach()
  yg_patch_once("${dir}/src/conn_thread.c" [=[		while ((ret = conn_thread_recv(conn_impl->sock, buffer, BUFFER_SIZE, &src)) > 0) {]=] [=[		while ((ret = conn_thread_recv(conn_impl->sock, buffer, BUFFER_SIZE, &src)) != 0) {
			if (ret == -SEMSGSIZE)
				continue; // YouGame: drop one oversized datagram, keep the connection
			if (ret < 0)
				break;]=])
  yg_patch_once("${dir}/src/conn_mux.c" [=[			if ((ret = conn_mux_recv(registry, buffer, BUFFER_SIZE, &src)) <= 0) {
				break;
			}]=] [=[			ret = conn_mux_recv(registry, buffer, BUFFER_SIZE, &src);
			if (ret == -SEMSGSIZE)
				continue; // YouGame: drop one oversized datagram, keep the connection
			if (ret <= 0)
				break;]=])
  yg_patch_once("${dir}/src/conn_mux.c" [=[		if (ret < 0) {
			conn_mux_fail(registry);]=] [=[		if (ret < 0 && ret != -SEMSGSIZE) {
			conn_mux_fail(registry);]=])
  yg_patch_once("${dir}/include/juice/juice.h"
"	void *user_ptr;

} juice_config_t;"
"	void *user_ptr;

	// YouGame patch (desktop/native/link/patch-libjuice.cmake): never use the agent's own socket
	// for a peer; checks, answers and data go only through a local TURN relayed candidate.
	bool relay_only;
	// YouGame patch: 0 lets libjuice choose the ICE role, 1 controlling, 2 controlled.
	int ice_role;

} juice_config_t;")

  yg_patch_once("${dir}/src/agent.c"
"	agent->config.user_ptr = config->user_ptr;"
"	agent->config.user_ptr = config->user_ptr;
	agent->config.relay_only = config->relay_only; // YouGame patch
	agent->config.ice_role = config->ice_role;     // YouGame patch")

  yg_patch_once("${dir}/src/agent.c"
"	agent->mode = AGENT_MODE_UNKNOWN;
	agent->selected_entry = NULL;"
"	// YouGame patch: an explicit role from the configuration.
	agent->mode = config->ice_role == 1   ? AGENT_MODE_CONTROLLING
	              : config->ice_role == 2 ? AGENT_MODE_CONTROLLED
	                                      : AGENT_MODE_UNKNOWN;
	agent->selected_entry = NULL;")

  yg_patch_once("${dir}/src/agent.c"
"	if (agent_add_candidate_pair(agent, NULL, remote))
		return -1;"
"	// YouGame patch: a relay-only agent never pairs its own socket with a peer.
	if (!agent->config.relay_only && agent_add_candidate_pair(agent, NULL, remote))
		return -1;")

  yg_patch_once("${dir}/src/agent.c"
"	if (msg->msg_method == STUN_METHOD_BINDING && msg->has_integrity) {
		JLOG_VERBOSE(\"STUN message is from the remote peer\");"
"	// YouGame patch: a relay-only agent drops peer STUN that did not come through its TURN server,
	// before it can become a peer-reflexive candidate or be answered from the agent's own socket.
	if (agent->config.relay_only && !relayed && msg->msg_method == STUN_METHOD_BINDING &&
	    msg->has_integrity) {
		JLOG_DEBUG(\"Relay-only: ignoring a direct STUN Binding from the peer\");
		return -1;
	}
	if (msg->msg_method == STUN_METHOD_BINDING && msg->has_integrity) {
		JLOG_VERBOSE(\"STUN message is from the remote peer\");")
  yg_patch_relay_nomination("${dir}")
  yg_patch_transport("${dir}")
  yg_patch_connected_turn("${dir}")
  yg_patch_socket_report("${dir}")
  yg_patch_handle_lifetime("${dir}")
  yg_patch_allocation_report("${dir}")
  yg_patch_turn_deallocate("${dir}")
endfunction()

# Pair epochs are agent-local, never reused, and checked under the same lock as selection/send.
function(yg_patch_transport dir)
  yg_patch_once("${dir}/include/juice/juice.h" [=[	int ice_role;]=] [=[	int ice_role;
	void (*cb_recv_pair)(juice_agent_t *, const char *, size_t, uint64_t, void *);
	void (*cb_pair_changed)(juice_agent_t *, uint64_t, bool, bool, void *);
	bool (*cb_wire)(juice_agent_t *, size_t, bool, void *);
	bool (*cb_remote_address)(const uint8_t *, uint16_t, void *);
	bool (*cb_remote_address6)(const uint8_t *, uint16_t, void *);
	bool (*cb_send_address)(const uint8_t *, size_t, uint16_t, void *);
	int max_remote_candidates;]=])
  yg_patch_once("${dir}/include/juice/juice.h" [=[JUICE_EXPORT int juice_send(juice_agent_t *agent, const char *data, size_t size);]=] [=[JUICE_EXPORT int juice_send(juice_agent_t *agent, const char *data, size_t size);
// Sends only if the exact selection epoch is still current. The check and send are atomic.
JUICE_EXPORT int juice_send_pair(juice_agent_t *, const char *, size_t, uint64_t);
JUICE_EXPORT uint64_t juice_selected_pair(juice_agent_t *, bool *, bool *);]=])
  yg_patch_once("${dir}/src/agent.h" [=[int agent_send(juice_agent_t *agent, const char *data, size_t size, int ds);]=] [=[int agent_send(juice_agent_t *agent, const char *data, size_t size, int ds);
bool agent_send_address_allowed(juice_agent_t *agent, const addr_record_t *record);]=])
  yg_patch_once("${dir}/src/agent.c" [=[int agent_direct_send(juice_agent_t *agent, const addr_record_t *dst, const char *data, size_t size,]=] [=[bool agent_send_address_allowed(juice_agent_t *agent, const addr_record_t *record) {
	if (!agent->config.cb_send_address) return true;
	if (record->addr.ss_family == AF_INET) {
		const struct sockaddr_in *sa = (const struct sockaddr_in *)&record->addr;
		return agent->config.cb_send_address((const uint8_t *)&sa->sin_addr, 4,
		    ntohs(sa->sin_port), agent->config.user_ptr);
	}
	if (record->addr.ss_family == AF_INET6) {
		const struct sockaddr_in6 *sa = (const struct sockaddr_in6 *)&record->addr;
		return agent->config.cb_send_address((const uint8_t *)&sa->sin6_addr, 16,
		    ntohs(sa->sin6_port), agent->config.user_ptr);
	}
	return false;
}

int agent_direct_send(juice_agent_t *agent, const addr_record_t *dst, const char *data, size_t size,]=])
  yg_patch_once("${dir}/src/agent.c" [=[int agent_relay_send(juice_agent_t *agent, agent_stun_entry_t *entry, const addr_record_t *dst,
                     const char *data, size_t size, int ds) {]=] [=[int agent_relay_send(juice_agent_t *agent, agent_stun_entry_t *entry, const addr_record_t *dst,
                     const char *data, size_t size, int ds) {
	if (!agent_send_address_allowed(agent, dst)) return -1;]=])
  yg_patch_once("${dir}/src/agent.c" [=[int agent_channel_send(juice_agent_t *agent, agent_stun_entry_t *entry, const addr_record_t *record,
                       const char *data, size_t size, int ds) {]=] [=[int agent_channel_send(juice_agent_t *agent, agent_stun_entry_t *entry, const addr_record_t *record,
                       const char *data, size_t size, int ds) {
	if (!agent_send_address_allowed(agent, record)) return -1;]=])
  yg_patch_once("${dir}/src/agent.h" [=[	ice_candidate_pair_t *selected_pair;]=] [=[	ice_candidate_pair_t *selected_pair;
	uint64_t pair_epoch;]=])
  yg_patch_once("${dir}/src/agent.c" [=[	agent->config.user_ptr = config->user_ptr;]=] [=[	agent->config.user_ptr = config->user_ptr;
	agent->config.cb_recv_pair = config->cb_recv_pair;
	agent->config.cb_pair_changed = config->cb_pair_changed;
	agent->config.cb_wire = config->cb_wire;
	agent->config.cb_remote_address = config->cb_remote_address;
	agent->config.cb_remote_address6 = config->cb_remote_address6;
	agent->config.cb_send_address = config->cb_send_address;
	agent->config.max_remote_candidates = config->max_remote_candidates;]=])
  yg_patch_once("${dir}/src/agent.c" [=[static char *alloc_string_copy]=] [=[// Called with the connection lock held, including all selection invalidations.
static void agent_select_entry(juice_agent_t *agent, agent_stun_entry_t *entry) {
	if (atomic_load(&agent->selected_entry) == entry) return;
	atomic_store(&agent->selected_entry, entry);
	++agent->pair_epoch;
	bool local_relay = entry && entry->relay_entry;
	bool relay = local_relay || (entry && entry->pair && entry->pair->remote &&
	                            entry->pair->remote->type == ICE_CANDIDATE_TYPE_RELAYED);
	if (agent->config.cb_pair_changed)
		agent->config.cb_pair_changed(agent, entry ? agent->pair_epoch : 0,
		                              local_relay, relay, agent->config.user_ptr);
}

static bool agent_remote_allowed(juice_agent_t *agent, const addr_record_t *record) {
	if (!agent->config.cb_remote_address) return true;
	if (record->addr.ss_family == AF_INET6) {
		const struct sockaddr_in6 *sa6 = (const struct sockaddr_in6 *)&record->addr;
		return agent->config.cb_remote_address6 && agent->config.cb_remote_address6(
		    (const uint8_t *)&sa6->sin6_addr, ntohs(sa6->sin6_port), agent->config.user_ptr);
	}
	if (record->addr.ss_family != AF_INET) return false;
	const struct sockaddr_in *sa = (const struct sockaddr_in *)&record->addr;
	return agent->config.cb_remote_address((const uint8_t *)&sa->sin_addr,
	                                      ntohs(sa->sin_port), agent->config.user_ptr);
}

static bool agent_remote_room(juice_agent_t *agent, const addr_record_t *record) {
	return !agent->config.max_remote_candidates ||
	       agent->remote.candidates_count < agent->config.max_remote_candidates ||
	       ice_find_candidate_from_addr(&agent->remote, record, ICE_CANDIDATE_TYPE_UNKNOWN);
}

JUICE_EXPORT uint64_t juice_selected_pair(juice_agent_t *agent, bool *local_relay, bool *relay) {
	conn_lock(agent);
	agent_stun_entry_t *entry = atomic_load(&agent->selected_entry);
	*local_relay = entry && entry->relay_entry;
	*relay = *local_relay || (entry && entry->pair && entry->pair->remote &&
	                         entry->pair->remote->type == ICE_CANDIDATE_TYPE_RELAYED);
	uint64_t epoch = entry ? agent->pair_epoch : 0;
	conn_unlock(agent);
	return epoch;
}

JUICE_EXPORT int juice_send_pair(juice_agent_t *agent, const char *data, size_t size, uint64_t epoch) {
	conn_lock(agent);
	int ret = epoch && epoch == agent->pair_epoch && atomic_load(&agent->selected_entry)
	              ? agent_send(agent, data, size, 0) : JUICE_ERR_FAILED;
	conn_unlock(agent);
	return ret;
}

static char *alloc_string_copy]=])
  # Every upstream selection write must pass through the epoch invalidation hook.
  yg_patch_once("${dir}/src/agent.c" [=[	atomic_store(&agent->selected_entry, NULL); // disallow sending
	return 0;]=] [=[	agent_select_entry(agent, NULL); // disallow sending
	return 0;]=])
  yg_patch_once("${dir}/src/agent.c" "\n\t\tatomic_store(&agent->selected_entry, NULL); // disallow sending" "\n\t\tagent_select_entry(agent, NULL); // disallow sending")
  yg_patch_once("${dir}/src/agent.c" "\n\t\t\tatomic_store(&agent->selected_entry, NULL); // disallow sending" "\n\t\t\tagent_select_entry(agent, NULL); // disallow sending")
  yg_patch_once("${dir}/src/agent.c" [=[					atomic_store(&agent->selected_entry, entry);]=] [=[					agent_select_entry(agent, entry);]=])
  yg_patch_once("${dir}/src/agent.c" [=[				atomic_store(&agent->selected_entry, nominated_entry); // for consistency]=] [=[				agent_select_entry(agent, nominated_entry); // for consistency]=])
  yg_patch_once("${dir}/src/agent.c" [=[	agent_input(agent, buf, len, src, NULL);]=] [=[	// Once per outer datagram: before STUN parsing, HMAC or TURN unwrapping.
	if (agent->config.cb_wire && !agent->config.cb_wire(agent, len, true, agent->config.user_ptr))
		return 0;
	agent_input(agent, buf, len, src, NULL);]=])
  yg_patch_once("${dir}/src/conn.c" [=[int conn_send(juice_agent_t *agent, const addr_record_t *dst, const char *data, size_t size,
              int ds) {]=] [=[int conn_send(juice_agent_t *agent, const addr_record_t *dst, const char *data, size_t size,
              int ds) {
	// YouGame: destination authorization also applies after ICE selection and on revocation.
	if (!agent_send_address_allowed(agent, dst)) return -1;
	// Bounds every wire response/check, including TURN framing, across the helper's agents.
	if (agent->config.cb_wire && !agent->config.cb_wire(agent, size, false, agent->config.user_ptr))
		return -1;]=])
  yg_patch_once("${dir}/src/agent.c" [=[		if (agent->config.cb_recv)
			agent->config.cb_recv(agent, buf, len, agent->config.user_ptr);]=] [=[		if (agent->config.cb_recv_pair) {
			// A packet on another registered pair cannot prove the selected destination: it arrives
			// with epoch 0. The two sides can select different pairs (relay-to-relay on one, direct
			// to the peer's relay on the other); the helper still takes its sealed data once up.
			agent->config.cb_recv_pair(agent, buf, len,
			                           entry == atomic_load(&agent->selected_entry) ? agent->pair_epoch : 0,
			                           agent->config.user_ptr);
		} else if (agent->config.cb_recv)
			agent->config.cb_recv(agent, buf, len, agent->config.user_ptr);]=])
  yg_patch_once("${dir}/src/agent.c" [=[		JLOG_VERBOSE("STUN message is from the remote peer");]=] [=[		// Before authentication, adoption, checks or replies: enforce the same source policy
		// and aggregate cap as signaling (peer-reflexive + signaled candidates together).
		if (!agent_remote_allowed(agent, src) || !agent_remote_room(agent, src)) return -1;
		JLOG_VERBOSE("STUN message is from the remote peer");]=])
  yg_patch_once("${dir}/src/agent.c" [=[	if (ice_add_candidate(&candidate, &agent->remote)) {
		JLOG_ERROR("Failed to add candidate to remote description");
		conn_unlock(agent);]=] [=[	if (!agent_remote_allowed(agent, &candidate.resolved) ||
	    !agent_remote_room(agent, &candidate.resolved)) {
		conn_unlock(agent);
		return JUICE_ERR_IGNORED;
	}
	// A signaled version of an already adopted peer-reflexive address uses the same slot.
	if (ice_find_candidate_from_addr(&agent->remote, &candidate.resolved, ICE_CANDIDATE_TYPE_UNKNOWN)) {
		conn_unlock(agent);
		return JUICE_ERR_SUCCESS;
	}
	if (ice_add_candidate(&candidate, &agent->remote)) {
		JLOG_ERROR("Failed to add candidate to remote description");
		conn_unlock(agent);]=])
  yg_patch_once("${dir}/src/agent.c" [=[	if (type != ICE_CANDIDATE_TYPE_PEER_REFLEXIVE) {]=] [=[	if (!agent_remote_allowed(agent, record) || !agent_remote_room(agent, record)) return -1;
	if (type != ICE_CANDIDATE_TYPE_PEER_REFLEXIVE) {]=])
endfunction()

# Connected TURN/UDP: no wildcard bind, no unconnected receive endpoint, no alternate destination.
# The helper supplies one already-resolved, validated IPv4 TURN host. Changes recreate the agent.
function(yg_patch_connected_turn dir)
  yg_patch_once("${dir}/src/udp.h" [=[	const char *bind_address;]=] [=[	const char *bind_address;
	const char *connect_address;
	uint16_t connect_port;]=])
  yg_patch_once("${dir}/src/agent.c" [=[	socket_config.bind_address = agent->config.bind_address;]=] [=[	socket_config.bind_address = agent->config.bind_address;
	if (agent->config.relay_only) {
		if (agent->config.turn_servers_count != 1 ||
		    !agent->config.turn_servers[0].host ||
		    !addr_is_numeric_hostname(agent->config.turn_servers[0].host) ||
		    !agent->config.turn_servers[0].port ||
		    agent->config.concurrency_mode != JUICE_CONCURRENCY_MODE_POLL)
			return -1; // fail closed: never fall back to an ordinary peer socket
		socket_config.connect_address = agent->config.turn_servers[0].host;
		socket_config.connect_port = agent->config.turn_servers[0].port;
	}]=])
  yg_patch_once("${dir}/src/udp.c" [=[socket_t udp_create_socket(const udp_socket_config_t *config) {]=] [=[socket_t udp_create_socket(const udp_socket_config_t *config) {
	if (config->connect_address) {
		struct sockaddr_in server;
		memset(&server, 0, sizeof(server));
		server.sin_family = AF_INET;
		server.sin_port = htons(config->connect_port);
		if (!config->connect_port || inet_pton(AF_INET, config->connect_address, &server.sin_addr) != 1)
			return INVALID_SOCKET;
		socket_t sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		if (sock == INVALID_SOCKET) return INVALID_SOCKET;
		ctl_t nonblocking = 1;
		// connect chooses a routed local address/ephemeral port. There is no bind(ANY) stage.
		if (connect(sock, (const struct sockaddr *)&server, sizeof(server)) != 0 ||
		    ioctlsocket(sock, FIONBIO, &nonblocking) != 0) {
			closesocket(sock);
			return INVALID_SOCKET;
		}
		// Match libjuice's ordinary UDP socket settings after connect.
#ifndef NO_PMTUDISC
		const sockopt_t df = IP_PMTUDISC_DO;
		setsockopt(sock, IPPROTO_IP, IP_MTU_DISCOVER, (const char *)&df, sizeof(df));
#elif defined(IP_DONTFRAG)
		const sockopt_t df = 1;
		setsockopt(sock, IPPROTO_IP, IP_DONTFRAG, (const char *)&df, sizeof(df));
#endif
		const sockopt_t buffer_size = 1 * 1024 * 1024;
		setsockopt(sock, SOL_SOCKET, SO_RCVBUF, (const char *)&buffer_size, sizeof(buffer_size));
		setsockopt(sock, SOL_SOCKET, SO_SNDBUF, (const char *)&buffer_size, sizeof(buffer_size));
		return sock;
	}]=])
  yg_patch_once("${dir}/src/udp.c" [=[int udp_sendto(socket_t sock, const char *data, size_t size, const addr_record_t *dst) {]=] [=[int udp_sendto(socket_t sock, const char *data, size_t size, const addr_record_t *dst) {
	struct sockaddr_storage peer;
	socklen_t peerlen = sizeof(peer);
	if (getpeername(sock, (struct sockaddr *)&peer, &peerlen) == 0) {
		// Even platforms that let sendto override a UDP connect cannot escape the TURN tuple.
		if (peer.ss_family != AF_INET || dst->addr.ss_family != AF_INET) return -1;
		const struct sockaddr_in *a = (const struct sockaddr_in *)&peer;
		const struct sockaddr_in *b = (const struct sockaddr_in *)&dst->addr;
		if (a->sin_port != b->sin_port || a->sin_addr.s_addr != b->sin_addr.s_addr) return -1;
		return send(sock, data, (socklen_t)size, 0);
	}]=])
  # Windows poll wake uses kernel events and socket events, with no loopback socket/exemption.
  yg_patch_once("${dir}/src/conn_poll.c" [=[	socket_t interrupt_sock;]=] [=[	HANDLE interrupt_event;]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[	udp_socket_config_t interrupt_config;
	memset(&interrupt_config, 0, sizeof(interrupt_config));
	interrupt_config.bind_address = "localhost";
	registry_impl->interrupt_sock = udp_create_socket(&interrupt_config);
	if (registry_impl->interrupt_sock == INVALID_SOCKET) {]=] [=[	registry_impl->interrupt_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!registry_impl->interrupt_event) {]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[	closesocket(registry_impl->interrupt_sock);]=] [=[	CloseHandle(registry_impl->interrupt_event);]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[	interrupt_pfd->fd = registry_impl->interrupt_sock;]=] [=[	(void)registry_impl;
	interrupt_pfd->fd = INVALID_SOCKET;
	interrupt_pfd->revents = 0;]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		char dummy;
		addr_record_t src;
		while (udp_recvfrom(interrupt_pfd->fd, &dummy, 1, &src) >= 0) {
			// Ignore
		}]=] [=[		// Kernel event consumed by conn_poll_run, no wake socket.]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[	if (udp_sendto_self(registry_impl->interrupt_sock, &dummy, 0) < 0) {
		if (sockerrno != SEAGAIN && sockerrno != SEWOULDBLOCK) {
			JLOG_WARN("Failed to interrupt poll by triggering socket, errno=%d", sockerrno);
		}
		return -1;
	}]=] [=[	(void)dummy;
	if (!SetEvent(registry_impl->interrupt_event)) return -1;]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		int ret = poll(pfds.pfds, pfds.size, (int)timediff);]=] [=[#ifdef _WIN32
		// One event per socket plus an explicit command wake. Never use host loopback.
		if (pfds.size > MAXIMUM_WAIT_OBJECTS) break;
		HANDLE events[MAXIMUM_WAIT_OBJECTS];
		registry_impl_t *impl = registry->impl;
		events[0] = impl->interrupt_event;
		nfds_t made = 1;
		bool valid = true;
		for (nfds_t i = 1; i < pfds.size; ++i) {
			events[i] = WSACreateEvent();
			if (events[i] == WSA_INVALID_EVENT) { valid = false; break; }
			++made;
			long mask = FD_READ | FD_CLOSE;
			if (pfds.pfds[i].events & POLLOUT) mask |= FD_CONNECT | FD_WRITE;
			if (WSAEventSelect(pfds.pfds[i].fd, events[i], mask) != 0) { valid = false; break; }
		}
		if (valid) WaitForMultipleObjects((DWORD)pfds.size, events, FALSE, (DWORD)timediff);
		for (nfds_t i = 1; i < made; ++i) {
			WSAEventSelect(pfds.pfds[i].fd, NULL, 0);
			WSACloseEvent(events[i]);
		}
		int ret = valid ? (pfds.size > 1 ? poll(pfds.pfds + 1, pfds.size - 1, 0) : 0) : -1;
#else
		int ret = poll(pfds.pfds, pfds.size, (int)timediff);
#endif]=])
endfunction()

# Boolean socket telemetry for acceptance tests; never an endpoint, packet or credential.
function(yg_patch_socket_report dir)
  yg_patch_once("${dir}/include/juice/juice.h" [=[	int ice_role;]=] [=[	int ice_role;
	void (*cb_socket)(bool, bool, bool, void *);]=])
  yg_patch_once("${dir}/src/agent.c" [=[	agent->config.user_ptr = config->user_ptr;]=] [=[	agent->config.user_ptr = config->user_ptr;
	agent->config.cb_socket = config->cb_socket;]=])
  yg_patch_once("${dir}/src/udp.h" [=[	uint16_t connect_port;]=] [=[	uint16_t connect_port;
	void (*cb_socket)(bool, bool, bool, void *);
	void *socket_user;]=])
  yg_patch_once("${dir}/src/agent.c" [=[	socket_config.bind_address = agent->config.bind_address;]=] [=[	socket_config.bind_address = agent->config.bind_address;
	socket_config.cb_socket = agent->config.cb_socket;
	socket_config.socket_user = agent->config.user_ptr;]=])
  yg_patch_once("${dir}/src/udp.c" [=[		return sock;
	}
	// Obtain local Address]=] [=[		struct sockaddr_in local, peer;
		socklen_t len = sizeof(local);
		bool valid = getsockname(sock, (struct sockaddr *)&local, &len) == 0 &&
		             local.sin_family == AF_INET && local.sin_addr.s_addr != htonl(INADDR_ANY);
		len = sizeof(peer);
		valid = valid && getpeername(sock, (struct sockaddr *)&peer, &len) == 0 &&
		        peer.sin_family == AF_INET && peer.sin_port == server.sin_port &&
		        peer.sin_addr.s_addr == server.sin_addr.s_addr;
		if (!valid) { closesocket(sock); return INVALID_SOCKET; }
		if (config->cb_socket) config->cb_socket(false, true, true, config->socket_user);
		return sock;
	}
	// Obtain local Address]=])
endfunction()

# POLL owns its socket/event wait snapshot. Prepare and process under conn_destroy's lock,
# but wait unlocked: the datagram data path also shares registry->mutex. A Windows socket
# generation rejects snapshots invalidated by close/reuse during the bounded event wait.
function(yg_patch_handle_lifetime dir)
  yg_patch_once("${dir}/src/conn_poll.c" [=[	HANDLE interrupt_event;]=] [=[	HANDLE interrupt_event;
	uint64_t socket_generation; // registry->mutex protects every socket create/close and snapshot]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[int conn_poll_run(conn_registry_t *registry) {]=] [=[#ifdef _WIN32
// Called under registry->mutex. A snapshot handle may now name a different live socket;
// detaching its event is safe, but polling/processing that stale snapshot is never safe.
static bool conn_poll_has_socket(conn_registry_t *registry, socket_t sock) {
	if (sock == INVALID_SOCKET) return false;
	for (int i = 0; i < registry->agents_size; ++i) {
		juice_agent_t *agent = registry->agents[i];
		if (!agent || !agent->conn_impl) continue;
		conn_impl_t *conn_impl = agent->conn_impl;
		if (conn_impl->udp_sock == sock || conn_impl->tcp_sock == sock) return true;
	}
	return false;
}
#endif

int conn_poll_run(conn_registry_t *registry) {]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		// One event per socket plus an explicit command wake. Never use host loopback.]=] [=[		// Rebuild under the same lock as socket creation/close. The prepare snapshot may
		// already be stale: prepare again after locking before touching any socket.
		mutex_lock(&registry->mutex);
		if (conn_poll_prepare(registry, &pfds, &next_timestamp) <= 0) {
			mutex_unlock(&registry->mutex);
			break;
		}
		// One event per socket plus an explicit command wake. Never use host loopback.]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		if (pfds.size > MAXIMUM_WAIT_OBJECTS) break;]=] [=[		if (pfds.size > MAXIMUM_WAIT_OBJECTS) {
			mutex_unlock(&registry->mutex);
			break;
		}]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		if (valid) WaitForMultipleObjects((DWORD)pfds.size, events, FALSE, (DWORD)timediff);
		for (nfds_t i = 1; i < made; ++i) {
			WSAEventSelect(pfds.pfds[i].fd, NULL, 0);
			WSACloseEvent(events[i]);
		}]=] [=[		const uint64_t socket_generation = impl->socket_generation;
		mutex_unlock(&registry->mutex);
		if (valid) WaitForMultipleObjects((DWORD)pfds.size, events, FALSE,
		                                  (DWORD)(timediff < 20 ? timediff : 20));
		mutex_lock(&registry->mutex);
		const bool unchanged = socket_generation == impl->socket_generation;
		for (nfds_t i = 1; i < made; ++i) {
			if (unchanged || conn_poll_has_socket(registry, pfds.pfds[i].fd))
				WSAEventSelect(pfds.pfds[i].fd, NULL, 0);
			WSACloseEvent(events[i]);
		}
		if (!unchanged) {
			// A close/reuse invalidates fd identity and agent attribution for this round.
			mutex_unlock(&registry->mutex);
			continue;
		}]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		int ret = valid ? (pfds.size > 1 ? poll(pfds.pfds + 1, pfds.size - 1, 0) : 0) : -1;]=] [=[		int ret = valid ? (pfds.size > 1 ? poll(pfds.pfds + 1, pfds.size - 1, 0) : 0) : -1;
		// Process only the unchanged snapshot while socket lifetimes remain protected.
		// All transient events have one owner (this thread) and are already closed.
		if (ret >= 0) conn_poll_process(registry, &pfds);
		mutex_unlock(&registry->mutex);]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		if (conn_poll_process(registry, &pfds) < 0)
			break;]=] [=[#ifndef _WIN32
		if (conn_poll_process(registry, &pfds) < 0)
			break;
#endif]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[	closesocket(conn_impl->udp_sock);
	closesocket(conn_impl->tcp_sock);]=] [=[	// TCP is normally unused (INVALID_SOCKET), or has already been closed on failure.
	// Consume only live owners; this also permits strict-handle-check regression runs.
	if (conn_impl->udp_sock != INVALID_SOCKET) {
		closesocket(conn_impl->udp_sock);
		conn_impl->udp_sock = INVALID_SOCKET;
#ifdef _WIN32
		++((registry_impl_t *)conn_impl->registry->impl)->socket_generation;
#endif
	}
	if (conn_impl->tcp_sock != INVALID_SOCKET) {
		closesocket(conn_impl->tcp_sock);
		conn_impl->tcp_sock = INVALID_SOCKET;
#ifdef _WIN32
		++((registry_impl_t *)conn_impl->registry->impl)->socket_generation;
#endif
	}]=])
  # conn_create/conn_destroy hold registry->mutex around init/cleanup. TCP changes
  # run under the same lock in conn_poll_process or conn_poll_tcp_connect.
  yg_patch_once("${dir}/src/conn_poll.c" [=[	mutex_init(&conn_impl->send_mutex, 0);]=] [=[#ifdef _WIN32
	++((registry_impl_t *)registry->impl)->socket_generation;
#endif
	mutex_init(&conn_impl->send_mutex, 0);]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		conn_impl->tcp_sock = tcp_create_socket(dst);]=] [=[		conn_impl->tcp_sock = tcp_create_socket(dst);
#ifdef _WIN32
		if (conn_impl->tcp_sock != INVALID_SOCKET)
			++((registry_impl_t *)conn_impl->registry->impl)->socket_generation;
#endif]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[		closesocket(conn_impl->tcp_sock);
		conn_impl->tcp_sock = INVALID_SOCKET;
	}
	memset(&conn_impl->tcp_ice_write_context]=] [=[		closesocket(conn_impl->tcp_sock);
		conn_impl->tcp_sock = INVALID_SOCKET;
#ifdef _WIN32
		++((registry_impl_t *)conn_impl->registry->impl)->socket_generation;
#endif
	}
	memset(&conn_impl->tcp_ice_write_context]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[				closesocket(conn_impl->tcp_sock);
				conn_impl->tcp_sock = INVALID_SOCKET;]=] [=[				closesocket(conn_impl->tcp_sock);
				conn_impl->tcp_sock = INVALID_SOCKET;
#ifdef _WIN32
				++((registry_impl_t *)conn_impl->registry->impl)->socket_generation;
#endif]=])
  yg_patch_once("${dir}/src/conn_poll.c" [=[error:
#ifndef _WIN32
	close(registry_impl->interrupt_pipe_out);]=] [=[error:
#ifdef _WIN32
	CloseHandle(registry_impl->interrupt_event);
#else
	close(registry_impl->interrupt_pipe_out);]=])
endfunction()

# Report allocation outcome and relay family; transport is UDP only. No addresses or response text.
function(yg_patch_allocation_report dir)
  yg_patch_once("${dir}/include/juice/juice.h" [=[	int ice_role;]=] [=[	int ice_role;
	void (*cb_turn_allocation)(int, bool, void *);]=])
  yg_patch_once("${dir}/src/agent.c" [=[	agent->config.user_ptr = config->user_ptr;]=] [=[	agent->config.user_ptr = config->user_ptr;
	agent->config.cb_turn_allocation = config->cb_turn_allocation;]=])
  yg_patch_once("${dir}/src/agent.c" [=[		JLOG_DEBUG("TURN allocate successful");]=] [=[		JLOG_DEBUG("TURN allocate successful");
		if (msg->relayed.len && agent->config.cb_turn_allocation)
			agent->config.cb_turn_allocation(200, msg->relayed.addr.ss_family == AF_INET6, agent->config.user_ptr);]=])
  yg_patch_once("${dir}/src/agent.c" [=[			JLOG_INFO("TURN allocation failed");
			entry->state = AGENT_STUN_ENTRY_STATE_FAILED;]=] [=[
			if (agent->config.cb_turn_allocation)
				agent->config.cb_turn_allocation(msg->error_code, false, agent->config.user_ptr);
			JLOG_INFO("TURN allocation failed");
			entry->state = AGENT_STUN_ENTRY_STATE_FAILED;]=])
endfunction()

# A provisional relay keeps carrying traffic during this wait. Final nomination waits for
# remote end-of-candidates and higher-priority checks (upstream's 2s rule once remote is done),
# with an absolute 3s cap inside this patch even if the remote never finishes trickling.
# Non-relayed pairs retain upstream behavior. There is still no renomination after completion.
function(yg_patch_relay_nomination dir)
  yg_patch_once("${dir}/src/agent.c" [=[int agent_bookkeeping(juice_agent_t *agent, timestamp_t *next_timestamp) {]=] [=[// 0 means nominate immediately; otherwise a monotonic deadline in ms.
static timestamp_t agent_nomination_deadline(const juice_agent_t *agent,
                                           const ice_candidate_pair_t *pair, int pending_count) {
	bool relayed = pair->local->type == ICE_CANDIDATE_TYPE_RELAYED ||
	               pair->remote->type == ICE_CANDIDATE_TYPE_RELAYED;
	if (relayed && !agent->config.relay_only && !agent->remote.finished)
		return agent->nomination_timestamp - NOMINATION_TIMEOUT + 3000;
	// PENDING includes checks in progress; the ordered scan counts only higher priorities.
	return pending_count != 0 ? agent->nomination_timestamp : 0;
}

int agent_bookkeeping(juice_agent_t *agent, timestamp_t *next_timestamp) {]=])
  yg_patch_once("${dir}/src/agent.c" [=[				if (pending_count == 0 ||
				    (agent->nomination_timestamp && now >= agent->nomination_timestamp)) {]=] [=[				timestamp_t nomination_deadline = agent_nomination_deadline(agent, selected_pair, pending_count);
				if (!nomination_deadline || now >= nomination_deadline) {]=])
  yg_patch_once("${dir}/src/agent.c" [=[				} else if (agent->nomination_timestamp &&
				           *next_timestamp > agent->nomination_timestamp) {
					*next_timestamp = agent->nomination_timestamp;]=] [=[				} else if (nomination_deadline && *next_timestamp > nomination_deadline) {
					*next_timestamp = nomination_deadline;]=])
endfunction()

# Upstream agent_destroy never deallocates (RFC 8656 section 7: Refresh with LIFETIME 0). Best
# effort, sent twice as one retransmitted transaction: the agent is going away, so no answer is
# awaited, and a 437/438 reply (already gone, stale nonce) lands on a fresh transaction id that
# matches no entry. Only entries that got the server's nonce can hold an allocation.
function(yg_patch_turn_deallocate dir)
  yg_patch_once("${dir}/src/agent.c" [=[void agent_destroy(juice_agent_t *agent) {]=] [=[static void agent_send_turn_deallocate(juice_agent_t *agent, const agent_stun_entry_t *entry) {
	stun_message_t msg;
	memset(&msg, 0, sizeof(msg));
	msg.msg_class = STUN_CLASS_REQUEST;
	msg.msg_method = STUN_METHOD_REFRESH;
	juice_random(msg.transaction_id, STUN_TRANSACTION_ID_SIZE);
	msg.lifetime = 0;
	msg.lifetime_set = true;
	msg.credentials = entry->turn->credentials;
	char buffer[BUFFER_SIZE];
	int size = stun_write(buffer, BUFFER_SIZE, &msg, entry->turn->password);
	if (size <= 0)
		return;
	for (int i = 0; i < 2; ++i)
		agent_direct_send(agent, &entry->record, buffer, size, 0);
}

void agent_destroy(juice_agent_t *agent) {]=])
  yg_patch_once("${dir}/src/agent.c" [=[	if (agent->conn_impl) {
		conn_destroy(agent);
	}]=] [=[	if (agent->conn_impl) {
		// YouGame: free this agent's TURN allocations before its socket closes.
		conn_lock(agent);
		for (int i = 0; i < agent->entries_count; ++i) {
			agent_stun_entry_t *entry = agent->entries + i;
			if (entry->type != AGENT_STUN_ENTRY_TYPE_RELAY)
				continue;
			// Until conn_destroy takes the agent out, bookkeeping may still run: a pending
			// Allocate must not go out after the Refresh and recreate the allocation, and a late
			// answer to it must match nothing.
			entry->state = AGENT_STUN_ENTRY_STATE_CANCELLED;
			entry->next_transmission = 0;
			juice_random(entry->transaction_id, STUN_TRANSACTION_ID_SIZE);
			if (entry->turn && *entry->turn->credentials.nonce != '\0')
				agent_send_turn_deallocate(agent, entry);
		}
		conn_unlock(agent);
		conn_destroy(agent);
	}]=])
endfunction()
