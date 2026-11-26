# check_layers.cmake 는 계층 사이 include 규칙을 검사하는 테스트입니다(ctest: architecture_layers).
# 계층이 서로의 헤더를 include 하면 메시지 버스로 분리한 의미가 없어지므로, 규칙 위반을 빌드와 별개로 잡습니다.
#
# 규칙: 각 디렉터리는 자기 자신과 아래 허용 목록의 디렉터리만 include 할 수 있다("" 로 둘러싼 프로젝트 include 만 검사).
#   bus        → (없음)
#   messages   → messages
#   common     → common
#   interpret  → messages, bus, common
#   state      → messages, bus, common
#   decide     → messages, bus, common
#   adapters/X → messages, bus, common   (다른 adapter·내부 계층 금지)
#   ui         → messages, bus, common
#   app        → 제한 없음(조립 지점, 테스트 tests/app 포함). tools/*.cpp 는 검사 대상이 아니다.
#   그 밖의 새 디렉터리 → 자기 자신 + messages, bus, common (닫힌 쪽 기본값)
#   tests/X    → X 의 규칙 + messages, bus, common (테스트는 메시지를 넣고 받으므로)
cmake_minimum_required(VERSION 3.20)

set(PROJECT_PREFIXES bus messages common interpret state decide adapters ui app)

function(allowed_for dir out)
    if(dir STREQUAL "bus")
        set(result bus)
    elseif(dir STREQUAL "messages")
        set(result messages)
    elseif(dir STREQUAL "common")
        set(result common)
    elseif(dir MATCHES "^adapters/([a-z_]+)")
        set(result "adapters/${CMAKE_MATCH_1}" messages bus common)
    elseif(dir MATCHES "^(interpret|state|decide|ui)")
        set(result ${CMAKE_MATCH_1} messages bus common)
    elseif(dir STREQUAL "app")
        set(result "*")
    else()
        # 목록에 없는 새 디렉터리는 계층으로 본다(닫힌 쪽 기본값). 조립 지점이어야 하면 위에 이름을 더한다.
        set(result ${dir} messages bus common)
    endif()
    set(${out} ${result} PARENT_SCOPE)
endfunction()

# 상대 경로(-DSOURCE_DIR=pi)로 부르면 GLOB 이 아무것도 찾지 못해 검사 없이 통과했다. 절대 경로로 바꾸고, 찾은 파일이 없으면 실패한다.
get_filename_component(SOURCE_DIR "${SOURCE_DIR}" ABSOLUTE)
set(violations "")
file(GLOB_RECURSE files RELATIVE ${SOURCE_DIR}
     ${SOURCE_DIR}/src/*.hpp ${SOURCE_DIR}/src/*.cpp ${SOURCE_DIR}/tests/*.hpp ${SOURCE_DIR}/tests/*.cpp)
if(NOT files)
    message(FATAL_ERROR "검사할 파일이 없다: ${SOURCE_DIR}/src, ${SOURCE_DIR}/tests (SOURCE_DIR 확인)")
endif()
foreach(file ${files})
    string(REGEX REPLACE "^(src|tests)/" "" rel ${file})
    string(REGEX MATCH "^adapters/[a-z_]+|^[a-z_]+" owner ${rel})
    allowed_for(${owner} allowed)
    if(allowed STREQUAL "*")
        continue()
    endif()
    if(file MATCHES "^tests/")
        list(APPEND allowed messages bus common)
    endif()
    file(STRINGS ${SOURCE_DIR}/${file} lines REGEX "^[ \t]*#[ \t]*include[ \t]*\"")
    foreach(line ${lines})
        string(REGEX MATCH "\"([^\"]+)\"" _ ${line})
        set(target ${CMAKE_MATCH_1})
        string(REGEX MATCH "^adapters/[a-z_]+|^[a-z_]+" target_owner ${target})
        list(FIND PROJECT_PREFIXES ${target_owner} known)
        string(REGEX MATCH "^[a-z_]+" target_root ${target})
        list(FIND PROJECT_PREFIXES ${target_root} known_root)
        if(known_root EQUAL -1)
            continue()   # 같은 디렉터리 상대 include 등 프로젝트 계층 경로가 아니면 넘어간다
        endif()
        list(FIND allowed ${target_owner} ok)
        if(ok EQUAL -1)
            list(APPEND violations "${file}: ${owner} 는 ${target} 를 include 할 수 없다 (허용: ${allowed})")
        endif()
    endforeach()
endforeach()

if(violations)
    list(JOIN violations "\n" text)
    message(FATAL_ERROR "계층 include 규칙 위반:\n${text}\n계층 사이에는 messages/ 와 bus/ 로만 연결한다(ARCHITECTURE.md).")
endif()
message(STATUS "계층 include 규칙 통과")
