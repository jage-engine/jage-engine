#pragma once
#include "jage/schema/schema.hpp"

namespace jage::schema {

// Run the registered ladder on a partial object without filling absent fields from defaults.
[[nodiscard]] bool migrate_fields(const Type& type, core::json::Value& fields, std::uint32_t version, std::string& error);

// Brings a whole struct a document holds to its type's version and stamps it, before one field of it is written. One that does not climb stays as it is.
void migrate_in_place(const Type& type, core::json::Value& object);

}  // namespace jage::schema
