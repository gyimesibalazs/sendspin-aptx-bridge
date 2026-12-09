# Tests for components/audio_pipe (host build with the POSIX platform layer).

add_executable(test_audio_pipe test_audio_pipe.c)
target_link_libraries(test_audio_pipe PRIVATE audio_pipe_host)
target_compile_options(test_audio_pipe PRIVATE -Wall -Wextra -Werror)

foreach(t wrap partial blocking flush underrun stress stress_flush gain unity fmt24 gain24)
    add_test(NAME audio_pipe.${t} COMMAND test_audio_pipe ${t})
    set_tests_properties(audio_pipe.${t} PROPERTIES TIMEOUT 120)
endforeach()
