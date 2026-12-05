# kx_market: derived market data - sparse memory-mapped candles, journal replay (time travel),
# and the external data codecs (Binance archives, Nasdaq ITCH 5.0).
add_library(kx_market STATIC
    src/binance.cpp
    src/candles.cpp
    src/itch.cpp
    src/replayer.cpp)
add_library(kx::market ALIAS kx_market)
target_include_directories(kx_market PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(kx_market PUBLIC kx_options kx::platform kx::schema kx::core kx::journal)
