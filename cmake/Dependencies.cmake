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

FetchContent_MakeAvailable(httplib yaml-cpp json spdlog googletest benchmark rapidcheck)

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

    # ONNX Runtime prebuilt binaries come from the official NuGet packages on
    # nuget.org. A .nupkg is a zip archive laid out as:
    #   build/native/include/            C/C++ headers (CPU package)
    #   buildTransitive/native/include/  C/C++ headers (GPU Linux package)
    #   runtimes/<rid>/native/           shared libraries, one directory per platform
    # One CPU package covers every supported platform, so the hash is the same on
    # all of them. Each SHA-256 below was computed from a download whose SHA-512
    # matches the packageHash published in the nuget.org catalog entry for that
    # package version.
    set(ORT_NUGET_INCLUDE_SUBDIR "build/native/include")
    if(CORTRIX_ONNX_RUNTIME_FLAVOR STREQUAL "cuda")
        if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
           NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
            message(FATAL_ERROR
                "CORTRIX_ONNX_RUNTIME_FLAVOR=cuda requires Linux x86_64")
        endif()
        # Microsoft.ML.OnnxRuntime.Gpu.Linux 1.17.1 (171094021 bytes). Its CUDA
        # provider links against CUDA 11.x and cuDNN 8.x.
        set(ORT_NUGET_ID "microsoft.ml.onnxruntime.gpu.linux")
        set(ORT_URL_HASH
            "SHA256=f0a0805acb901ebb6ca68877f8bcdd34a6d439767b04f396353c487ca17d9e9a")
        set(ORT_NUGET_INCLUDE_SUBDIR "buildTransitive/native/include")
        set(ORT_NUGET_RID "linux-x64")
        add_compile_definitions(CORTRIX_HAS_CUDA)
        message(STATUS "ONNX Runtime CUDA flavor enabled (Linux x86_64)")
    else()
        # Microsoft.ML.OnnxRuntime 1.17.1 (83644213 bytes).
        set(ORT_NUGET_ID "microsoft.ml.onnxruntime")
        set(ORT_URL_HASH
            "SHA256=60493669633f99542a0a3e4dd17bfa9542cbfcd9852ef672f8c36ce6a9d2d935")
        if(APPLE AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
            set(ORT_NUGET_RID "osx-arm64")
        elseif(APPLE)
            set(ORT_NUGET_RID "osx-x64")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
               CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
            set(ORT_NUGET_RID "linux-arm64")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            set(ORT_NUGET_RID "linux-x64")
        else()
            message(WARNING "ONNX Runtime: unsupported platform, disabling")
            set(CORTRIX_USE_ONNX OFF)
        endif()
    endif()

    if(CORTRIX_USE_ONNX)
        set(ORT_URL "https://api.nuget.org/v3-flatcontainer/${ORT_NUGET_ID}/${ONNXRUNTIME_VERSION}/${ORT_NUGET_ID}.${ONNXRUNTIME_VERSION}.nupkg")
        # DOWNLOAD_NAME gives the archive a .zip name: CMake picks the extractor
        # from the file extension and does not know .nupkg.
        FetchContent_Declare(
            onnxruntime
            URL ${ORT_URL}
            URL_HASH ${ORT_URL_HASH}
            DOWNLOAD_NAME ${ORT_NUGET_ID}.${ONNXRUNTIME_VERSION}.zip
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
        # directory that already has it (FETCHCONTENT_SOURCE_DIR_ONNXRUNTIME
        # pointing at an existing include/ + lib/ tree) is used as is.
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
