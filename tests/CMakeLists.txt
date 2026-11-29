add_executable(fastbook_tests test_spsc.cpp test_linear_probing_table.cpp test_order_book.cpp test_buffer_pool.cpp test_two_tier_levels.cpp test_swiss_table.cpp test_memory_worker.cpp test_order_book_growth.cpp)

target_link_libraries(fastbook_tests
        PRIVATE fastbook_options
        PRIVATE orderbook
        PRIVATE common
        PRIVATE feed
        PRIVATE pipeline
        PRIVATE GTest::gtest_main
)

include(GoogleTest)
gtest_discover_tests(fastbook_tests DISCOVERY_TIMEOUT 30 DISCOVERY_MODE PRE_TEST)