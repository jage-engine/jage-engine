#pragma once

namespace jage::assets { class Database; }

namespace jage::scripting {

// The asset database a host bound, for code every profile holds (the sequencer's simulation documents): the services library installs the reader, a build without it has none.
void set_project_assets(assets::Database* (*reader)());
[[nodiscard]] assets::Database* project_assets();

}  // namespace jage::scripting
