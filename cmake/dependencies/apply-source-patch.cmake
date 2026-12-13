find_program(GIT_EXECUTABLE git REQUIRED)
get_filename_component(source_parent "${source_dir}" DIRECTORY)
# FetchContent's source directory can be inside the application's own worktree.
# Keep git apply relative to the unpacked dependency.
set(git_apply "${CMAKE_COMMAND}" -E env --unset=GIT_DIR --unset=GIT_WORK_TREE
    "GIT_CEILING_DIRECTORIES=${source_parent}" "${GIT_EXECUTABLE}" apply --unidiff-zero)
execute_process(
    COMMAND ${git_apply} --reverse --check "${patch_file}"
    WORKING_DIRECTORY "${source_dir}"
    OUTPUT_QUIET ERROR_QUIET RESULT_VARIABLE already_applied
)
if(NOT already_applied EQUAL 0)
    execute_process(
        COMMAND ${git_apply} "${patch_file}"
        WORKING_DIRECTORY "${source_dir}"
        COMMAND_ERROR_IS_FATAL ANY
    )
endif()
