include(FetchContent)

# cpp-httplib (header-only HTTP server)
FetchContent_Declare(
    httplib
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG        v0.18.3
)

# yaml-cpp (YAML parser)
FetchContent_Declare(
    yaml-cpp
    GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
    GIT_TAG        0.8.0
)

# nlohmann/json (JSON library)
FetchContent_Declare(
    json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# spdlog (logging)
FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.14.1
)

# Google Test (testing framework)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.17.0
)

# rapidcheck (property-based testing; R9 robustness lane). Test-only — linked only
# by the unit-test target. RC_ENABLE_GTEST exposes the `rapidcheck_gtest` interface
# target that provides the <rapidcheck/gtest.h> RC_GTEST_PROP macro, which integrates
# a property as a normal gtest case. Pinned to a commit (rapidcheck is unversioned).
FetchContent_Declare(
    rapidcheck
    GIT_REPOSITORY https://github.com/emil-e/rapidcheck.git
    GIT_TAG        ff6af6fc683159deb51c543b065eba14dfcf329b  # 2023-12, last stable HEAD
)
set(RC_ENABLE_GTEST ON CACHE BOOL "" FORCE)

# hnswlib (vector index): NOT fetched anymore — vendored in-tree as the F01
# P-HNSW shallow fork at src/store/phnsw/hnswlib/ (see CMakeLists.txt there).

# SQLite amalgamation
FetchContent_Declare(
    sqlite3
    URL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

# Google Benchmark (performance benchmarking)
FetchContent_Declare(
    benchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG        v1.9.1
)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)

FetchContent_MakeAvailable(httplib yaml-cpp json spdlog)

# Only targets under tests/ link these dependencies.
if(BUILD_TESTS)
    FetchContent_MakeAvailable(googletest benchmark rapidcheck)
endif()

# --- CoreML support (Apple platforms only) ---
if(APPLE)
    find_library(COREML_FRAMEWORK CoreML)
    find_library(FOUNDATION_FRAMEWORK Foundation)
    if(COREML_FRAMEWORK AND FOUNDATION_FRAMEWORK)
        set(CORTRIX_HAS_COREML ON)
        add_compile_definitions(CORTRIX_HAS_COREML)
        message(STATUS "CoreML support enabled")
    else()
        message(STATUS "CoreML not available, using CPU only")
    endif()
endif()

# --- ONNX Runtime (pre-built binary for real embeddings) ---
option(CORTRIX_USE_ONNX "Enable ONNX Runtime for real embedding inference" ON)
set(CORTRIX_ONNX_RUNTIME_FLAVOR "cpu" CACHE STRING
    "ONNX Runtime distribution flavor (cpu or cuda; cuda is Linux x86_64 only)")
set_property(CACHE CORTRIX_ONNX_RUNTIME_FLAVOR PROPERTY STRINGS cpu cuda)
string(TOLOWER "${CORTRIX_ONNX_RUNTIME_FLAVOR}" CORTRIX_ONNX_RUNTIME_FLAVOR)
if(NOT CORTRIX_ONNX_RUNTIME_FLAVOR MATCHES "^(cpu|cuda)$")
    message(FATAL_ERROR
        "CORTRIX_ONNX_RUNTIME_FLAVOR must be 'cpu' or 'cuda', got '${CORTRIX_ONNX_RUNTIME_FLAVOR}'")
endif()

# F22: lock the ONNX Runtime ABI *major* version this binary is built against.
# Within one major (1.x), ONNX Runtime keeps ABI compatibility, so a same-major
# upgrade (e.g. 1.17 -> 1.19) is just a `.so`/dylib swap + restart — no rebuild.
# Crossing a major (1.x -> 2.x, every few years) is the only case that needs a
# rebuild with this flag bumped. cortrix::onnx::StartupValidator compares this
# compiled expectation against the loaded runtime's actual version at startup and
# fails fast (CX_ERR_ONNXRT_VERSION_MISMATCH) if they disagree. Default "1".
set(ONNXRT_MAJOR_VERSION "1" CACHE STRING "ONNX Runtime ABI major version (compatible range this binary is built for)")
add_compile_definitions(CORTRIX_ONNXRT_EXPECTED_MAJOR=${ONNXRT_MAJOR_VERSION})

if(CORTRIX_USE_ONNX)
    set(ONNXRUNTIME_VERSION "1.17.1")

    # ONNX Runtime prebuilt binaries come from one of two official sources, each
    # pinned by SHA-256:
    #   1. the release archive on GitHub (primary, the source used so far);
    #   2. the same version's NuGet package on nuget.org, which ONNX Runtime also
    #      documents as an install source for C/C++ (fallback).
    # The fallback is used only when the GitHub download fails (for example HTTP
    # 404 or no network). A GitHub archive that downloads but does not match its
    # pinned hash stops the configure instead: the official file changed, and a
    # person should look at it before the build switches sources.
    #
    # The GitHub archive has include/ and lib/ at the top. A .nupkg is a zip
    # archive laid out as:
    #   build/native/include/            C/C++ headers (CPU package)
    #   buildTransitive/native/include/  C/C++ headers (GPU Linux package)
    #   runtimes/<rid>/native/           shared libraries, one directory per platform
    # One CPU package covers every supported platform, so its hash is the same on
    # all of them. Each NuGet SHA-256 below was computed from a download whose
    # SHA-512 matches the packageHash in the nuget.org catalog entry for that
    # package version and whose Microsoft author signature verifies.
    set(ORT_GITHUB_BASE
        "https://github.com/microsoft/onnxruntime/releases/download/v${ONNXRUNTIME_VERSION}")
    set(ORT_NUGET_INCLUDE_SUBDIR "build/native/include")
    if(CORTRIX_ONNX_RUNTIME_FLAVOR STREQUAL "cuda")
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
           NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
            message(FATAL_ERROR
                "CORTRIX_ONNX_RUNTIME_FLAVOR=cuda requires Linux x86_64")
        endif()
        set(ORT_GITHUB_FILE "onnxruntime-linux-x64-gpu-${ONNXRUNTIME_VERSION}.tgz")
        # Official v1.17.1 asset: 170787228 bytes. GitHub's legacy release metadata
        # does not publish a digest; this SHA-256 was independently reproduced from
        # three retained copies whose name and byte size match the official asset.
        set(ORT_GITHUB_HASH
            "SHA256=613c53745ea4960ed368f6b3ab673558bb8561c84a8fa781b4ea7fb4a4340be4")
        # Microsoft.ML.OnnxRuntime.Gpu.Linux 1.17.1 (171094021 bytes). Its CUDA
        # provider links against CUDA 11.x and cuDNN 8.x.
        set(ORT_NUGET_ID "microsoft.ml.onnxruntime.gpu.linux")
        set(ORT_NUGET_HASH
            "SHA256=f0a0805acb901ebb6ca68877f8bcdd34a6d439767b04f396353c487ca17d9e9a")
        set(ORT_NUGET_INCLUDE_SUBDIR "buildTransitive/native/include")
        set(ORT_NUGET_RID "linux-x64")
        add_compile_definitions(CORTRIX_HAS_CUDA)
        message(STATUS "ONNX Runtime CUDA flavor enabled (Linux x86_64)")
    else()
        # Microsoft.ML.OnnxRuntime 1.17.1 (83644213 bytes).
        set(ORT_NUGET_ID "microsoft.ml.onnxruntime")
        set(ORT_NUGET_HASH
            "SHA256=60493669633f99542a0a3e4dd17bfa9542cbfcd9852ef672f8c36ce6a9d2d935")
        if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
            set(ORT_GITHUB_FILE "onnxruntime-osx-arm64-${ONNXRUNTIME_VERSION}.tgz")
            set(ORT_GITHUB_HASH
                "SHA256=89566f424624a7ad9a7d9d5e413c44b9639a994d7171cf409901d125b16e2bb3")
            set(ORT_NUGET_RID "osx-arm64")
        elseif(APPLE)
            set(ORT_GITHUB_FILE "onnxruntime-osx-x86_64-${ONNXRUNTIME_VERSION}.tgz")
            set(ORT_GITHUB_HASH
                "SHA256=86c6b6896434084ff5086eebc4e9ea90be1ed4d46743f92864f46ee43e7b5059")
            set(ORT_NUGET_RID "osx-x64")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
               CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
            set(ORT_GITHUB_FILE "onnxruntime-linux-aarch64-${ONNXRUNTIME_VERSION}.tgz")
            set(ORT_GITHUB_HASH
                "SHA256=70b6f536bb7ab5961d128e9dbd192368ac1513bffb74fe92f97aac342fbd0ac1")
            set(ORT_NUGET_RID "linux-arm64")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set(ORT_GITHUB_FILE "onnxruntime-linux-x64-${ONNXRUNTIME_VERSION}.tgz")
            set(ORT_GITHUB_HASH
                "SHA256=89b153af88746665909c758a06797175ae366280cbf25502c41eb5955f9a555e")
            set(ORT_NUGET_RID "linux-x64")
        else()
            message(WARNING "ONNX Runtime: unsupported platform, disabling")
            set(CORTRIX_USE_ONNX OFF)
        endif()
    endif()

    if(CORTRIX_USE_ONNX)
        set(ORT_GITHUB_URL "${ORT_GITHUB_BASE}/${ORT_GITHUB_FILE}")
        set(ORT_NUGET_URL "https://api.nuget.org/v3-flatcontainer/${ORT_NUGET_ID}/${ONNXRUNTIME_VERSION}/${ORT_NUGET_ID}.${ONNXRUNTIME_VERSION}.nupkg")

        if(FETCHCONTENT_SOURCE_DIR_ONNXRUNTIME OR FETCHCONTENT_FULLY_DISCONNECTED)
            # Nothing is downloaded: FetchContent uses the given directory, or the
            # one populated by an earlier configure.
            set(ORT_ARCHIVE "${ORT_GITHUB_URL}")
            set(ORT_ARCHIVE_HASH "${ORT_GITHUB_HASH}")
        else()
            # Download here rather than through FetchContent so that a failed
            # GitHub download can fall back to NuGet. FetchContent then extracts
            # the local file and checks its hash again.
            set(ORT_DOWNLOAD_DIR "${FETCHCONTENT_BASE_DIR}/onnxruntime-download")
            set(ORT_GITHUB_ARCHIVE "${ORT_DOWNLOAD_DIR}/${ORT_GITHUB_FILE}")
            # A .zip name: CMake picks the extractor from the file extension and
            # does not know .nupkg.
            set(ORT_NUGET_ARCHIVE
                "${ORT_DOWNLOAD_DIR}/${ORT_NUGET_ID}.${ONNXRUNTIME_VERSION}.zip")

            # Sets <out_var> to TRUE when <file> holds the pinned content, from an
            # earlier configure or a new download; FALSE when the download fails.
            # Content that downloads but does not match <hash> is a fatal error.
            function(cortrix_ort_download url file hash out_var)
                string(REPLACE "=" ";" _ort_hash "${hash}")
                list(GET _ort_hash 0 _ort_algo)
                list(GET _ort_hash 1 _ort_want)
                if(EXISTS "${file}")
                    file(${_ort_algo} "${file}" _ort_have)
                    if(_ort_have STREQUAL _ort_want)
                        set(${out_var} TRUE PARENT_SCOPE)
                        return()
                    endif()
                    file(REMOVE "${file}")
                endif()
                message(STATUS "ONNX Runtime: downloading ${url}")
                file(DOWNLOAD "${url}" "${file}.part"
                    STATUS _ort_status INACTIVITY_TIMEOUT 120 TLS_VERIFY ON)
                list(GET _ort_status 0 _ort_code)
                if(NOT _ort_code EQUAL 0)
                    list(GET _ort_status 1 _ort_message)
                    message(STATUS
                        "ONNX Runtime: download failed (${_ort_code}: ${_ort_message})")
                    file(REMOVE "${file}.part")
                    set(${out_var} FALSE PARENT_SCOPE)
                    return()
                endif()
                file(${_ort_algo} "${file}.part" _ort_have)
                if(NOT _ort_have STREQUAL _ort_want)
                    file(REMOVE "${file}.part")
                    message(FATAL_ERROR
                        "ONNX Runtime: ${url} does not match the pinned hash "
                        "(expected ${_ort_want}, got ${_ort_have}). Not falling back "
                        "to another source; check the official release first.")
                endif()
                file(RENAME "${file}.part" "${file}")
                set(${out_var} TRUE PARENT_SCOPE)
            endfunction()

            cortrix_ort_download("${ORT_GITHUB_URL}" "${ORT_GITHUB_ARCHIVE}"
                "${ORT_GITHUB_HASH}" ORT_GITHUB_OK)
            if(ORT_GITHUB_OK)
                set(ORT_ARCHIVE "${ORT_GITHUB_ARCHIVE}")
                set(ORT_ARCHIVE_HASH "${ORT_GITHUB_HASH}")
                message(STATUS "ONNX Runtime ${ONNXRUNTIME_VERSION}: GitHub release archive")
            else()
                message(WARNING
                    "ONNX Runtime: the GitHub release archive could not be downloaded; "
                    "using the official NuGet package from nuget.org instead")
                cortrix_ort_download("${ORT_NUGET_URL}" "${ORT_NUGET_ARCHIVE}"
                    "${ORT_NUGET_HASH}" ORT_NUGET_OK)
                if(NOT ORT_NUGET_OK)
                    message(FATAL_ERROR
                        "ONNX Runtime ${ONNXRUNTIME_VERSION} could not be downloaded from "
                        "${ORT_GITHUB_URL} or ${ORT_NUGET_URL}. Point "
                        "FETCHCONTENT_SOURCE_DIR_ONNXRUNTIME at an extracted copy to build offline.")
                endif()
                set(ORT_ARCHIVE "${ORT_NUGET_ARCHIVE}")
                set(ORT_ARCHIVE_HASH "${ORT_NUGET_HASH}")
                message(STATUS "ONNX Runtime ${ONNXRUNTIME_VERSION}: NuGet package (${ORT_NUGET_RID})")
            endif()
        endif()

        FetchContent_Declare(
            onnxruntime
            URL "${ORT_ARCHIVE}"
            URL_HASH ${ORT_ARCHIVE_HASH}
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(onnxruntime)

        # The rest of the build, the Dockerfiles and the coverage scripts expect
        #   ${onnxruntime_SOURCE_DIR}/include/
        #   ${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.so.<version>   (Linux)
        #   ${onnxruntime_SOURCE_DIR}/lib/libonnxruntime.<version>.dylib (macOS)
        # The NuGet package ships the library unversioned (libonnxruntime.so /
        # libonnxruntime.dylib) while its SONAME / install name carries the
        # version, so the file has to exist under the versioned name for the
        # linked binaries to load it. Stage that layout once per extraction. A
        # directory that already has it (the GitHub release archive, or
        # FETCHCONTENT_SOURCE_DIR_ONNXRUNTIME pointing at an existing
        # include/ + lib/ tree) is used as is.
        if(APPLE)
            set(ORT_NUGET_LIB_NAME "libonnxruntime.dylib")
            set(ORT_LIB_NAME "libonnxruntime.${ONNXRUNTIME_VERSION}.dylib")
        else()
            set(ORT_NUGET_LIB_NAME "libonnxruntime.so")
            set(ORT_LIB_NAME "libonnxruntime.so.${ONNXRUNTIME_VERSION}")
        endif()
        set(ORT_INCLUDE_DIR "${onnxruntime_SOURCE_DIR}/include")
        set(ORT_LIB_DIR "${onnxruntime_SOURCE_DIR}/lib")
        set(ORT_NUGET_NATIVE_DIR
            "${onnxruntime_SOURCE_DIR}/runtimes/${ORT_NUGET_RID}/native")

        if(NOT EXISTS "${ORT_LIB_DIR}/${ORT_LIB_NAME}" OR
           NOT EXISTS "${ORT_INCLUDE_DIR}/onnxruntime_cxx_api.h")
            set(ORT_NUGET_INCLUDE_DIR
                "${onnxruntime_SOURCE_DIR}/${ORT_NUGET_INCLUDE_SUBDIR}")
            if(NOT EXISTS "${ORT_NUGET_NATIVE_DIR}/${ORT_NUGET_LIB_NAME}" OR
               NOT EXISTS "${ORT_NUGET_INCLUDE_DIR}/onnxruntime_cxx_api.h")
                message(FATAL_ERROR
                    "ONNX Runtime ${ONNXRUNTIME_VERSION} not found in ${onnxruntime_SOURCE_DIR}. "
                    "Expected either include/onnxruntime_cxx_api.h and lib/${ORT_LIB_NAME}, "
                    "or the NuGet package layout with ${ORT_NUGET_INCLUDE_SUBDIR}/onnxruntime_cxx_api.h "
                    "and runtimes/${ORT_NUGET_RID}/native/${ORT_NUGET_LIB_NAME}.")
            endif()

            file(MAKE_DIRECTORY "${ORT_INCLUDE_DIR}" "${ORT_LIB_DIR}")
            file(GLOB ORT_NUGET_HEADERS "${ORT_NUGET_INCLUDE_DIR}/*.h")
            file(COPY ${ORT_NUGET_HEADERS} DESTINATION "${ORT_INCLUDE_DIR}")
            if(APPLE)
                # The package keeps coreml_provider_factory.h only next to the
                # iOS framework. It is a plain C declaration of
                # OrtSessionOptionsAppendExecutionProvider_CoreML, which the
                # macOS libraries in the same package export.
                set(ORT_NUGET_COREML_HEADER
                    "${onnxruntime_SOURCE_DIR}/runtimes/ios/native/onnxruntime.xcframework/ios-arm64/onnxruntime.framework/Headers/coreml_provider_factory.h")
                if(EXISTS "${ORT_NUGET_COREML_HEADER}")
                    file(COPY "${ORT_NUGET_COREML_HEADER}" DESTINATION "${ORT_INCLUDE_DIR}")
                elseif(CORTRIX_HAS_COREML)
                    message(FATAL_ERROR
                        "ONNX Runtime: coreml_provider_factory.h not found in ${onnxruntime_SOURCE_DIR}")
                endif()
            endif()

            # Execution provider libraries (CUDA flavor) sit next to the core
            # library and keep their names. Copy them first and the core library
            # last: its versioned name is what marks the staging as complete.
            file(GLOB ORT_NUGET_PROVIDER_LIBS
                "${ORT_NUGET_NATIVE_DIR}/libonnxruntime_providers_*.so")
            if(ORT_NUGET_PROVIDER_LIBS)
                file(COPY ${ORT_NUGET_PROVIDER_LIBS} DESTINATION "${ORT_LIB_DIR}"
                    FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                                     GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
            endif()
            file(CREATE_LINK "${ORT_LIB_NAME}" "${ORT_LIB_DIR}/${ORT_NUGET_LIB_NAME}" SYMBOLIC)
            configure_file("${ORT_NUGET_NATIVE_DIR}/${ORT_NUGET_LIB_NAME}"
                "${ORT_LIB_DIR}/${ORT_LIB_NAME}" COPYONLY)
            file(CHMOD "${ORT_LIB_DIR}/${ORT_LIB_NAME}"
                PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                            GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
            message(STATUS
                "ONNX Runtime ${ONNXRUNTIME_VERSION} staged from NuGet layout (${ORT_NUGET_RID})")
        endif()

        # Create interface target for ONNX Runtime
        add_library(onnxruntime_lib INTERFACE)
        target_include_directories(onnxruntime_lib INTERFACE
            ${ORT_INCLUDE_DIR}
        )
        target_link_libraries(onnxruntime_lib INTERFACE
            ${ORT_LIB_DIR}/${ORT_LIB_NAME}
        )
    endif()
endif()

# SQLite: build as a library from amalgamation
FetchContent_GetProperties(sqlite3)
if(NOT sqlite3_POPULATED)
    FetchContent_Populate(sqlite3)
    add_library(sqlite3 STATIC ${sqlite3_SOURCE_DIR}/sqlite3.c)
    target_include_directories(sqlite3 PUBLIC ${sqlite3_SOURCE_DIR})
    target_compile_definitions(sqlite3 PRIVATE
        SQLITE_ENABLE_FTS5
        SQLITE_ENABLE_JSON1
        # SQLITE_THREADSAFE=1 (serialized), NOT =2 (multi-thread). The catalog.db
        # handle (owned by CatalogDb) is borrowed and used concurrently by multiple
        # threads — the GC background thread (GcManager) and HTTP request threads
        # (F12) — with no owner-level mutex. Under multi-thread mode (=2), concurrent
        # use of a single connection is undefined behavior and crashed intermittently
        # (GcThreadTest.LoopRunsSweep SEGFAULT, ~2/3 in isolation). Serialized mode
        # gives each connection its own recursive mutex: independent connections
        # (per-Unit store.db in the F05 pool) still run fully in parallel; only
        # concurrent use of the SAME connection is serialized. The cost is an
        # uncontended lock/unlock per API call on single-threaded connections
        # (negligible) plus real serialization on the shared catalog connection
        # (low-volume metadata, cached behind F12 bloom filter).
        # Phase-2 perf upgrade path (per-connection owner mutex / per-thread WAL
        # connections) is tracked in hub PHASE2_BACKLOG (TD-CATALOG-CONN-CONCURRENCY).
        SQLITE_THREADSAFE=1
    )
endif()
