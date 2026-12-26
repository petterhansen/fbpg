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
    CrashHandler.cpp
    CrashHandler.h
    FactorioSync.cpp
    FactorioSync.h
    MainWindow.cpp
    MainWindow.h
    BlueprintView.cpp
    BlueprintView.h
    SpriteLoader.cpp
    SpriteLoader.h
    DataProcessor.cpp
    DataProcessor.h
    MachineGraphicsItem.cpp
    MachineGraphicsItem.h
    NoWheelComboBox.h
    ProductionPlanner.cpp
    LpSolver.cpp
    PipelineLayout.cpp
    FoldLayout.cpp
    TrainStation.cpp
    SynthLayout.cpp
    HumanLayout.cpp
    PowerPlant.cpp
    PowerPlantSearch.cpp
    TrainStation.cpp
    PlannerImport.cpp
    PlannerImport.h
    PlannerImportDialog.cpp
    PlannerImportDialog.h
    LoadAnalysis.cpp
    LoadAnalysis.h
    resources/resources.qrc
)
if(WIN32)
    target_sources(FactorioBlueprintGenerator PRIVATE resources/app.rc)
endif()

target_link_libraries(FactorioBlueprintGenerator PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    nlohmann_json::nlohmann_json
    zlibstatic
)

# On Windows, copy the Qt DLLs and plugins next to the exe after each build
# so it can be started directly.
if(WIN32)
    get_target_property(_qmake Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin "${_qmake}" DIRECTORY)
    find_program(WINDEPLOYQT windeployqt HINTS "${_qt_bin}")
    if(WINDEPLOYQT)
        add_custom_command(TARGET FactorioBlueprintGenerator POST_BUILD
            COMMAND "${WINDEPLOYQT}"
                    $<IF:$<CONFIG:Debug>,--debug,--release>
                    --no-translations
                    --no-opengl-sw
                    --no-system-d3d-compiler
                    --no-system-dxc-compiler
                    --no-network
                    --no-svg
                    "$<TARGET_FILE:FactorioBlueprintGenerator>"
            COMMENT "Deploying lean Qt DLLs with windeployqt"
            VERBATIM)
    else()
        message(WARNING "windeployqt not found; Qt DLLs will not be copied next to the exe")
    endif()
endif()

# Layout test driver (not built by default):
#   cmake --build build --config Release --target layout_check
#   build\Release\layout_check.exe all | python tools/validate_layout.py game-json/data.json
add_executable(layout_check EXCLUDE_FROM_ALL
    tools/layout_check.cpp
    DataProcessor.cpp
    ProductionPlanner.cpp
    LpSolver.cpp
    PipelineLayout.cpp
    FoldLayout.cpp
    TrainStation.cpp
    SynthLayout.cpp
    HumanLayout.cpp
    PowerPlant.cpp
    PowerPlantSearch.cpp
    TrainStation.cpp
    PlannerImport.cpp
    LoadAnalysis.cpp
)
target_include_directories(layout_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(layout_check PRIVATE Qt6::Core nlohmann_json::nlohmann_json zlibstatic)

# Test of the Factorio data converter (not built by default):
#   cmake --build build --config Release --target sync_test
#   build\Release\sync_test.exe
add_executable(sync_test EXCLUDE_FROM_ALL
    tools/sync_test.cpp
    FactorioSync.cpp
)
target_include_directories(sync_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sync_test PRIVATE Qt6::Core nlohmann_json::nlohmann_json)

# Load overlay screenshot (not built by default):
#   build\Release\overlay_shot.exe item-advanced-circuit 2 out.png
add_executable(overlay_shot EXCLUDE_FROM_ALL
    tools/overlay_shot.cpp
    BlueprintView.cpp
    BlueprintView.h
    MachineGraphicsItem.cpp
    DataProcessor.cpp
    ProductionPlanner.cpp
    LpSolver.cpp
    PipelineLayout.cpp
    FoldLayout.cpp
    TrainStation.cpp
    SynthLayout.cpp
    HumanLayout.cpp
    PowerPlant.cpp
    PowerPlantSearch.cpp
    LoadAnalysis.cpp
)
target_include_directories(overlay_shot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(overlay_shot PRIVATE Qt6::Core Qt6::Gui Qt6::Widgets nlohmann_json::nlohmann_json zlibstatic)
