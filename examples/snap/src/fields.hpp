// Named fields in hash maps.
#ifndef SNAP_FIELDS_HPP
#define SNAP_FIELDS_HPP

#include "xitdb.hpp"

#include <stdexcept>
#include <string>
#include <string_view>

namespace snap {

// Hash maps are keyed by hash, so the name of a field is only stored if we
// ask for it with putKey. Nothing here reads the names back, but storing
// them keeps the file self-describing, and it's free: a name of up to 8
// bytes fits in the slot that the map has for it anyway.
inline void put(const xitdb::WriteHashMap &map, std::string_view name, const xitdb::Data &value) {
    map.putKey(xitdb::sha1(name), name);
    map.put(xitdb::sha1(name), value);
}

/// For when the value is a collection: a cursor to where it goes.
inline xitdb::WriteCursor putCursor(const xitdb::WriteHashMap &map, std::string_view name) {
    map.putKey(xitdb::sha1(name), name);
    return map.putCursor(xitdb::sha1(name));
}

/// A field that has to be there. Its absence means that the file wasn't
/// written by snap.
inline xitdb::ReadCursor field(const xitdb::ReadHashMap &map, std::string_view name) {
    const auto cursor = map.getCursor(xitdb::sha1(name));
    if (!cursor) throw std::runtime_error("Not a snap database: missing \"" + std::string(name) + "\"");
    return *cursor;
}

} // namespace snap

#endif // SNAP_FIELDS_HPP
