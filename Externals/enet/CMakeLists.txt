add_subdirectory(enet)

dolphin_disable_warnings(enet)
add_library(enet::enet ALIAS enet)
target_include_directories(enet PUBLIC enet/include ${CMAKE_CURRENT_SOURCE_DIR})
target_sources(enet PRIVATE InProcess.cpp)
target_compile_features(enet PRIVATE cxx_std_20)
if(WIN32)
  target_compile_definitions(enet PRIVATE NOMINMAX)
endif()

# ENet's protocol always calls the public socket functions in InProcess.cpp. Real sockets
# go to enet_native_* (the normal platform implementation, or BO's IPv4/IPv6 dispatcher).
set(native_sockets)
set(v4_sockets)
foreach(op create bind get_address send receive destroy)
  list(APPEND native_sockets enet_socket_${op}=enet_native_socket_${op})
  list(APPEND v4_sockets enet_socket_${op}=enet_v4_socket_${op})
endforeach()

if(ORCA_BRAWL_ONLINE)
  set(ENET_IPV6_DIR ${CMAKE_SOURCE_DIR}/Externals/BrawlOnlineCore/enet-ipv6)
  target_sources(enet PRIVATE ${ENET_IPV6_DIR}/enet_ipv6.c)
  target_include_directories(enet PUBLIC ${ENET_IPV6_DIR})
  target_compile_definitions(enet PUBLIC ENET_BRAWL_IPV6=1)
  set_source_files_properties(${ENET_IPV6_DIR}/enet_ipv6.c TARGET_DIRECTORY enet
    PROPERTIES COMPILE_DEFINITIONS "${native_sockets}")
  set(platform_renames ${v4_sockets}
    enet_socket_connect=enet_v4_socket_connect
    enet_address_set_host_ip=enet_v4_address_set_host_ip
    enet_address_set_host=enet_v4_address_set_host
    enet_address_get_host_ip=enet_v4_address_get_host_ip
    enet_address_get_host=enet_v4_address_get_host
  )
else()
  set(platform_renames ${native_sockets})
endif()

# Neither wait nor set_option is wrapped by BO.
list(APPEND platform_renames
  enet_socket_wait=enet_native_socket_wait
  enet_socket_set_option=enet_native_socket_set_option)
set_source_files_properties(enet/win32.c enet/unix.c TARGET_DIRECTORY enet
  PROPERTIES COMPILE_DEFINITIONS "${platform_renames}")
