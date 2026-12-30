#pragma once

// A reader of JSON (RFC 8259), for the index, the manifests and the
// configuration of a container image. It is mym's own: what it must read is
// small, and what it reads is untrusted (IMP-CTR-002).

#include "common.hpp"

#include <string_view>

namespace mymcli::container {

struct Json {
    enum class Kind { null, boolean, number, string, array, object };

    Kind kind = Kind::null;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> items;
    /// Of an object: the names of its members, and the value of each, in
    /// the order they were written.
    std::vector<std::string> names;
    std::vector<Json> values;

    /// Reads one JSON value, which must be all of the text. Throws Failure
    /// for what is not JSON, or is nested deeper than anything honest is.
    static Json parse(std::string_view text);

    bool is(Kind which) const noexcept { return kind == which; }
    /// The member of an object with that name, the last if there are
    /// several; null if this is no object or has none.
    const Json* find(std::string_view name) const noexcept;
    /// The string a member holds, or nothing if it is absent or no string.
    std::string text(std::string_view name) const;
    /// The strings an array member holds; none if it is absent or null.
    /// Throws Failure if it is anything else, or holds what is no string.
    std::vector<std::string> strings(std::string_view name) const;
};

} // namespace mymcli::container
