# The Brawl Online direct build (ORCA_BO_SERVERS=hers-full) as a public PRODUCTION build.
#
# orca_bo_direct_public(<out>): ON only when every one of these holds; anything else keeps the
# refusals in Source/Core/Core/CMakeLists.txt and Core/Orca/BrawlOnline/CMakeLists.txt.
#   ORCA_BRAWL_ONLINE=ON, ORCA_BO_SERVERS=hers-full, ORCA_BO_LIVE=ON
#   no staging build (ORCA_STAGING_BUILD in the environment) and not YouGame's test site
#   the pinned flat-bundle key is the PRODUCTION key's public half, exactly
# Tools/orca/bundle-key-guard.py and Tools/orca-package-macos.sh carry the same rule.
# Tools/orca/test_bo_direct_public.py runs it over every flavour and key.
set(ORCA_PRODUCTION_BUNDLE_KEY 3b658bd504fde78f3ddd9bcb04a93a095df737fbbe657e83ba373f994cfcd87f)

function(orca_bo_direct_public out)
  set(${out} OFF PARENT_SCOPE)
  if(ORCA_BRAWL_ONLINE AND ORCA_BO_LIVE AND "${ORCA_BO_SERVERS}" STREQUAL "hers-full" AND
     NOT YOUGAME_STAGING AND
     ("$ENV{ORCA_STAGING_BUILD}" STREQUAL "" OR "$ENV{ORCA_STAGING_BUILD}" STREQUAL "0") AND
     "${ORCA_BUNDLE_PUBLIC_KEY}" STREQUAL "${ORCA_PRODUCTION_BUNDLE_KEY}")
    set(${out} ON PARENT_SCOPE)
  endif()
endfunction()
