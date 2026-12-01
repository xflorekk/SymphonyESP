cmake_minimum_required(VERSION 3.16)

# Wskazujemy katalog z komponentami projektu głównego
set(EXTRA_COMPONENT_DIRS "../components")

# Kompilujemy podkatalog test/ dla komponentu abuf (później dopiszesz tu "adec" "ai2s" "pipeline")
set(TEST_COMPONENTS "abuf")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(symphony_test_app)