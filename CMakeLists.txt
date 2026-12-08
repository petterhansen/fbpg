cmake_minimum_required(VERSION 3.16)
project(FactorioBlueprintGenerator VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Qt6 COMPONENTS Core Gui Widgets REQUIRED)

include(FetchContent)

# Fetch nlohmann/json
FetchContent_Declare(
    json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG v3.11.3
)
FetchContent_MakeAvailable(json)

# Fetch zlib
FetchContent_Declare(
    zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG v1.3.1
)
set(SKIP_INSTALL_ALL ON CACHE BOOL "Skip zlib install rules" FORCE)
FetchContent_MakeAvailable(zlib)

add_executable(FactorioBlueprintGenerator
    main.cpp
    MainWindow.cpp
    MainWindow.h
    BlueprintView.cpp
    BlueprintView.h
    DataProcessor.cpp
    DataProcessor.h
    MachineGraphicsItem.cpp
    MachineGraphicsItem.h
)

target_link_libraries(FactorioBlueprintGenerator PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    nlohmann_json::nlohmann_json
    zlibstatic
)
