# Applies the settings shared by all of mym's own targets. Third-party targets
# never go through here, so they keep their own standards and warning levels.
function(mym_configure_target target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    set_target_properties(${target} PROPERTIES
        CXX_EXTENSIONS OFF
        C_VISIBILITY_PRESET hidden
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        COMPILE_WARNING_AS_ERROR ${MYM_WARNINGS_AS_ERRORS})

    if(MSVC)
        # C4324 says that a structure was padded because of an alignment that
        # was asked for: a hart is aligned to a cache line, and so is whatever
        # holds one.
        target_compile_options(${target} PRIVATE
            /W4 /wd4324 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion
            $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual>)
    endif()
endfunction()
