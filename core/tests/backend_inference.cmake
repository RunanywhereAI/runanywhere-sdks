# Engine options, targets, and runtime availability are only final after engines/.
# Keep these registrations out of core/tests' earlier configure pass, including
# on a warm cache where yesterday's availability flags may still be present.
function(rac_add_backend_inference_tests)
    set(_tests_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    set(_core_dir "${_tests_dir}/..")
    get_directory_property(_tests_binary_dir DIRECTORY "${_tests_dir}" BINARY_DIR)
    get_directory_property(_compile_options DIRECTORY "${_tests_dir}" COMPILE_OPTIONS)
    get_directory_property(_compile_definitions DIRECTORY "${_tests_dir}" COMPILE_DEFINITIONS)

    # These are private to core/tests. Import the same context its existing
    # helpers use, rather than relying on variables leaking into the root scope.
    foreach(_variable _RAC_COMMONS_TESTS_HAVE_PROTOBUF Protobuf_INCLUDE_DIRS
                      Protobuf_LIBRARIES RAC_ABSL_LIBS RAC_PROTOBUF_COMPILE_OPTIONS)
        get_directory_property(${_variable} DIRECTORY "${_tests_dir}"
                               DEFINITION ${_variable})
    endforeach()

    set(_registered_suites "")
    set(_inference_targets "")
    if(TARGET rac_backend_llamacpp)
        add_executable(test_llm "${_tests_dir}/test_llm.cpp")
        target_link_libraries(test_llm PRIVATE rac_commons rac_backend_llamacpp)
        target_compile_features(test_llm PRIVATE cxx_std_20)
        add_test(NAME llm_tests COMMAND test_llm --run-all)
        set_tests_properties(llm_tests PROPERTIES LABELS "native;inference;llm")
        list(APPEND _registered_suites llm_tests)
        list(APPEND _inference_targets test_llm)
    endif()

    if(TARGET rac_backend_rag AND TARGET rac_backend_llamacpp AND
       TARGET rac_backend_onnx AND _RAC_COMMONS_TESTS_HAVE_PROTOBUF)
        add_executable(test_rag_e2e "${_tests_dir}/test_rag_e2e.cpp")
        target_include_directories(test_rag_e2e PRIVATE "${_core_dir}/src")
        target_link_libraries(test_rag_e2e PRIVATE
            rac_commons rac_backend_llamacpp rac_backend_onnx)
        target_compile_features(test_rag_e2e PRIVATE cxx_std_17)
        rac_test_define_have_protobuf(test_rag_e2e)
        target_compile_definitions(test_rag_e2e PRIVATE
            RAG_SAMPLE_DOC_PATH="${_tests_dir}/data/rag_sample.md")
        add_test(NAME rag_e2e_tests COMMAND test_rag_e2e)
        set_tests_properties(rag_e2e_tests PROPERTIES LABELS "native;inference;rag")
        list(APPEND _registered_suites rag_e2e_tests)
        list(APPEND _inference_targets test_rag_e2e)
    endif()

    set(_speech_targets "")
    if(TARGET rac_backend_onnx AND TARGET rac_backend_sherpa AND RAC_SHERPA_ONNX_AVAILABLE)
        foreach(_modality vad stt tts)
            set(_target "test_${_modality}")
            add_executable(${_target} "${_tests_dir}/${_target}.cpp")
            target_link_libraries(${_target} PRIVATE
                rac_commons rac_backend_onnx rac_backend_sherpa)
            target_compile_features(${_target} PRIVATE cxx_std_20)
            add_test(NAME ${_modality}_tests COMMAND ${_target} --run-all)
            set_tests_properties(${_modality}_tests PROPERTIES
                LABELS "native;inference;sherpa;${_modality}")
            list(APPEND _registered_suites ${_modality}_tests)
            list(APPEND _speech_targets ${_target})
        endforeach()

        if(TARGET rac_backend_llamacpp AND _RAC_COMMONS_TESTS_HAVE_PROTOBUF)
            add_executable(test_voice_agent "${_tests_dir}/test_voice_agent.cpp")
            target_link_libraries(test_voice_agent PRIVATE
                rac_commons rac_backend_llamacpp rac_backend_onnx rac_backend_sherpa)
            target_compile_features(test_voice_agent PRIVATE cxx_std_20)
            rac_test_define_have_protobuf(test_voice_agent)
            add_test(NAME voice_agent_real_inference_tests COMMAND test_voice_agent --run-all)
            set_tests_properties(voice_agent_real_inference_tests PROPERTIES
                LABELS "native;inference;sherpa;voice")
            list(APPEND _registered_suites voice_agent_real_inference_tests)
            list(APPEND _speech_targets test_voice_agent)
        endif()
    else()
        message(STATUS "Speech/voice inference tests omitted: ONNX and real Sherpa runtime required")
    endif()

    foreach(_target IN LISTS _speech_targets)
        target_include_directories(${_target} PRIVATE "${RAC_ROOT_DIR}/engines/sherpa")
        if(APPLE)
            set_target_properties(${_target} PROPERTIES
                BUILD_RPATH "${_core_dir}/third_party/onnxruntime-macos/lib"
                INSTALL_RPATH "${_core_dir}/third_party/onnxruntime-macos/lib")
        elseif(UNIX)
            set_target_properties(${_target} PROPERTIES
                BUILD_RPATH "$ORIGIN;${_core_dir}/third_party/sherpa-onnx-linux/lib"
                INSTALL_RPATH "$ORIGIN;${_core_dir}/third_party/sherpa-onnx-linux/lib")
        endif()
    endforeach()
    list(APPEND _inference_targets ${_speech_targets})

    # Preserve the binary paths consumed by the local integration runners.
    foreach(_target IN LISTS _inference_targets)
        target_include_directories(${_target} PRIVATE
            "${_tests_dir}" "${_core_dir}/include" "${_core_dir}/src")
        target_compile_options(${_target} PRIVATE ${_compile_options})
        target_compile_definitions(${_target} PRIVATE ${_compile_definitions})
        rac_link_archive_deps(${_target})
        set_target_properties(${_target} PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${_tests_binary_dir}")
    endforeach()
    foreach(_test llm_tests rag_e2e_tests vad_tests stt_tests tts_tests
                  voice_agent_real_inference_tests)
        if(TEST ${_test})
            set_tests_properties(${_test} PROPERTIES WORKING_DIRECTORY "${_tests_binary_dir}")
        endif()
    endforeach()

    if(WIN32 AND _speech_targets)
        FetchContent_GetProperties(onnxruntime)
        if(onnxruntime_SOURCE_DIR AND EXISTS "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll")
            foreach(_target IN LISTS _speech_targets)
                add_custom_command(TARGET ${_target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${onnxruntime_SOURCE_DIR}/lib/onnxruntime.dll"
                        $<TARGET_FILE_DIR:${_target}>)
            endforeach()
        endif()
    endif()

    # The engine-owned inspector suite registers before this module runs.
    if(TARGET test_sherpa_model_inspector)
        list(APPEND _registered_suites sherpa_model_inspector_tests)
    endif()

    # Export the suites actually registered so discovery checks do not duplicate
    # these gates in Python.
    list(SORT _registered_suites)
    string(REPLACE ";" "\n" _registered_suite_lines "${_registered_suites}")
    if(_registered_suite_lines)
        string(APPEND _registered_suite_lines "\n")
    endif()
    file(WRITE "${CMAKE_BINARY_DIR}/backend-inference-suites.txt" "${_registered_suite_lines}")
endfunction()

rac_add_backend_inference_tests()
