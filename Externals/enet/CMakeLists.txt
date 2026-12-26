add_subdirectory(enet)

if(COMMAND dolphin_disable_warnings)
  dolphin_disable_warnings(enet)
endif()
add_library(enet::enet ALIAS enet)
target_include_directories(enet PUBLIC enet/include)

if(ORCA_BRAWL_ONLINE)
  # IPv6 for ENet, from the Brawl Online core (Externals/BrawlOnlineCore/enet-ipv6/enet_ipv6.h),
  # built as its Dolphin tree builds it: upstream's platform file keeps its code, its socket and
  # address functions renamed to enet_v4_*; enet_ipv6.c defines the real names, which call
  # upstream's for IPv4 sockets and do IPv6 only for its own.
  set(ENET_V4_RENAMES
    enet_socket_create=enet_v4_socket_create
    enet_socket_bind=enet_v4_socket_bind
    enet_socket_get_address=enet_v4_socket_get_address
    enet_socket_connect=enet_v4_socket_connect
    enet_socket_send=enet_v4_socket_send
    enet_socket_receive=enet_v4_socket_receive
    enet_socket_destroy=enet_v4_socket_destroy
    enet_address_set_host_ip=enet_v4_address_set_host_ip
    enet_address_set_host=enet_v4_address_set_host
    enet_address_get_host_ip=enet_v4_address_get_host_ip
    enet_address_get_host=enet_v4_address_get_host
  )
  set(ENET_IPV6_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../BrawlOnlineCore/enet-ipv6)
  set_source_files_properties(enet/win32.c enet/unix.c TARGET_DIRECTORY enet
    PROPERTIES COMPILE_DEFINITIONS "${ENET_V4_RENAMES}")
  target_sources(enet PRIVATE ${ENET_IPV6_DIR}/enet_ipv6.c)
  target_include_directories(enet PUBLIC ${ENET_IPV6_DIR})
  target_compile_definitions(enet PUBLIC ENET_BRAWL_IPV6=1)
endif()
