# MDFeed is a header-only start()/stop() interface. Implementations live with
# their venues under src/venues/ (or in the venue's own repository).
add_library(md_feed INTERFACE)
target_link_libraries(md_feed INTERFACE
    slick_sim_core
)

# pcap replay support: pcap_reader.hpp and pcap_replay_source.hpp are header-only. The reader
# parses pcap/pcapng itself and decompresses .zst/.gz in process, so a venue that replays
# captures links slick_sim_pcap (md_feed carries it too) for zstd and zlib. Absent without
# them, or when SLICK_SIM_ENABLE_PCAP_FEED is OFF.
if(SLICK_SIM_ENABLE_PCAP_FEED)
    # GLOBAL: the tests and the venues, in other directories, link these through slick_sim_pcap.
    find_package(ZLIB QUIET GLOBAL)
    find_package(zstd CONFIG QUIET GLOBAL)
    set(_slick_sim_zstd)
    foreach(_target zstd::libzstd zstd::libzstd_shared zstd::libzstd_static)
        if(TARGET ${_target})
            set(_slick_sim_zstd ${_target})
            break()
        endif()
    endforeach()
    if(NOT _slick_sim_zstd)
        # A distribution's zstd may ship only a pkg-config file.
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(SLICK_SIM_ZSTD QUIET IMPORTED_TARGET GLOBAL libzstd)
            if(SLICK_SIM_ZSTD_FOUND)
                set(_slick_sim_zstd PkgConfig::SLICK_SIM_ZSTD)
            endif()
        endif()
    endif()

    if(_slick_sim_zstd AND TARGET ZLIB::ZLIB)
        message(STATUS "Found zstd and zlib: pcap replay support enabled")
        add_library(slick_sim_pcap INTERFACE)
        add_library(slick::sim_pcap ALIAS slick_sim_pcap)
        target_link_libraries(slick_sim_pcap INTERFACE ${_slick_sim_zstd} ZLIB::ZLIB)
        target_link_libraries(md_feed INTERFACE slick_sim_pcap)
    else()
        message(STATUS "zstd or zlib not found: pcap replay support disabled")
    endif()
endif()

# The pcap replay feed base (state machine, pacing, control channel). Venues derive from
# it and add slick_sim_pcap_feed to their DEPENDS. Needs zstd, zlib and the TCP gateway's
# slick-socket for the control channel's TCP server, so it only exists when all are there.
if(TARGET slick_sim_pcap AND SLICK_SIM_ENABLE_TCP_GATEWAY)
    add_library(slick_sim_pcap_feed STATIC pcap_feed.cpp pcap_control_server.cpp)
    add_library(slick::sim_pcap_feed ALIAS slick_sim_pcap_feed)
    # Venue code that offers a pcap feed is compiled under this, so it still builds without one.
    target_compile_definitions(slick_sim_pcap_feed PUBLIC SLICK_SIM_HAS_PCAP_FEED=1)
    target_link_libraries(slick_sim_pcap_feed PUBLIC
        md_feed
        slick_sim_pcap
        slick::socket
    )
endif()
