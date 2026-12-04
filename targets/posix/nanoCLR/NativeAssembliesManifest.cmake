#
# Copyright (c) .NET Foundation and Contributors
# See LICENSE file in the project root for full license information.
#

# Writes native_assemblies.json for the posix target, in the schema FindNF_NativeAssemblies.cmake writes for the other
# targets (schemaVersion 1: target, nanoCLRVersion, nativeAssemblies [{name, contractHash, variant}]). Tools check a
# PE's native contract hash against it before deploying; nanoCLR refuses a mismatch at load (CLRStartup.cpp).
#
# The posix interop table is written by hand (posix_stubs.cpp, g_CLR_InteropAssembliesNativeData), so the manifest
# lists the table's entries whose definition is in a source file this build compiles. Conditional entries (#if around
# the table line) follow their sources, which the same options add.
#
# The table and every source holding a definition are configure dependencies: a hash that changes (regenerated stubs,
# an upstream sync) reconfigures the build, so the manifest never goes stale beside a rebuilt binary.
function(nano_posix_write_native_manifest target table_source manifest_target version)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${table_source}")
    file(READ "${table_source}" table_text)
    string(REGEX MATCH "g_CLR_InteropAssembliesNativeData\\[\\][ \t\r\n]*=[ \t\r\n]*{[^}]*}" table_block "${table_text}")
    if(table_block STREQUAL "")
        message(FATAL_ERROR "native manifest: no g_CLR_InteropAssembliesNativeData table in ${table_source}")
    endif()
    # a commented-out entry is not registered
    string(REGEX REPLACE "//[^\n]*" "" table_block "${table_block}")
    string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" "" table_block "${table_block}")
    string(REGEX MATCHALL "&g_CLR_AssemblyNative_[A-Za-z0-9_]+" table_entries "${table_block}")
    list(TRANSFORM table_entries REPLACE "^&" "")

    get_target_property(sources ${target} SOURCES)
    get_target_property(source_dir ${target} SOURCE_DIR)
    set(found_symbols)
    set(manifest_assemblies "[]")
    set(index 0)
    foreach(source IN LISTS sources)
        if(NOT source MATCHES "\\.(c|cpp)$")
            continue()
        endif()
        if(NOT IS_ABSOLUTE "${source}")
            set(source "${source_dir}/${source}")
        endif()
        file(READ "${source}" text)
        # { "<name>", <hash or #if-selected hash pair>, method_lookup ...
        string(REGEX MATCHALL
            "CLR_RT_NativeAssemblyData[ \t\r\n]+g_CLR_AssemblyNative_[A-Za-z0-9_]+[ \t\r\n]*=[ \t\r\n]*{[ \t\r\n]*\"[^\"]*\"[^}]*"
            definitions "${text}")
        foreach(definition IN LISTS definitions)
            string(REGEX MATCH "g_CLR_AssemblyNative_[A-Za-z0-9_]+" symbol "${definition}")
            if(NOT symbol IN_LIST table_entries)
                continue()
            endif()
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
            string(REGEX MATCH "\"([^\"]*)\"" _ "${definition}")
            set(name "${CMAKE_MATCH_1}")
            set(variant "")
            if(definition MATCHES "#if[ \t]+CONFIG_NF_FEATURE_SUPPORT_REFLECTION[ \t\r\n]+0x([0-9A-Fa-f]+)[^#]*#elif[ \t]+!CONFIG_NF_FEATURE_SUPPORT_REFLECTION[ \t\r\n]+0x([0-9A-Fa-f]+)")
                # mscorlib: posix builds with reflection (Include/nf_config.h)
                set(hash "${CMAKE_MATCH_1}")
                set(variant "reflection")
            elseif(definition MATCHES "\"[ \t\r\n]*,[ \t\r\n]*0x([0-9A-Fa-f]+)[ \t\r\n]*,")
                set(hash "${CMAKE_MATCH_1}")
            elseif(symbol STREQUAL "g_CLR_AssemblyNative_nanoFramework_Runtime_Events_EventSink_DriverProcs")
                # EventSink's driver hook (DRIVER_INTERRUPT_METHODS_CHECKSUM), not an assembly a program deploys;
                # FindNF_NativeAssemblies.cmake leaves it out too
                message(STATUS "native_assemblies.json: ${name} (${symbol}) is a driver hook, left out")
                list(APPEND found_symbols ${symbol})
                continue()
            else()
                message(FATAL_ERROR "native manifest: no literal contract hash for ${symbol} in ${source}")
            endif()
            string(TOUPPER "${hash}" hash)
            set(entry "{}")
            string(JSON entry SET "${entry}" "name" "\"${name}\"")
            string(JSON entry SET "${entry}" "contractHash" "\"0x${hash}\"")
            if(NOT variant STREQUAL "")
                string(JSON entry SET "${entry}" "variant" "\"${variant}\"")
            endif()
            string(JSON manifest_assemblies SET "${manifest_assemblies}" ${index} "${entry}")
            math(EXPR index "${index} + 1")
            list(APPEND found_symbols ${symbol})
        endforeach()
    endforeach()

    # a table entry whose source this build compiles must have been found; the conditional ones (#if) may be absent
    string(REGEX REPLACE "#if[^\n]*\n[^\n]*\n#endif" "" unconditional_block "${table_block}")
    string(REGEX MATCHALL "&g_CLR_AssemblyNative_[A-Za-z0-9_]+" unconditional "${unconditional_block}")
    list(TRANSFORM unconditional REPLACE "^&" "")
    foreach(symbol IN LISTS unconditional)
        if(NOT symbol IN_LIST found_symbols)
            message(FATAL_ERROR "native manifest: ${symbol} is in the interop table but no compiled source defines it")
        endif()
    endforeach()

    set(manifest "{}")
    string(JSON manifest SET "${manifest}" "schemaVersion" "1")
    string(JSON manifest SET "${manifest}" "target" "\"${manifest_target}\"")
    string(JSON manifest SET "${manifest}" "nanoCLRVersion" "\"${version}\"")
    string(JSON manifest SET "${manifest}" "nativeAssemblies" "${manifest_assemblies}")
    file(WRITE "${CMAKE_BINARY_DIR}/native_assemblies.json" "${manifest}\n")
    message(STATUS "native_assemblies.json: ${index} native assemblies")
endfunction()
