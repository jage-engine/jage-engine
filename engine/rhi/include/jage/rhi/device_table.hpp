#pragma once
// What a real device answered when it was asked: a null device answers with it, so the programs a start needs are known without that device (manual 08, "Device tables").
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

struct DeviceTable {
    std::string date;  // the day the device was asked, "2026-12-26"
    Capabilities capabilities;
    std::array<std::uint32_t, static_cast<std::size_t>(Format::Count)> usages{};  // by Format: the TextureUsage bits the device takes, each asked on its own
    bool copy_report = true;  // a table captured before the copy report keeps its original fields
};

// The table of a device as it answers now; `date` is the caller's.
[[nodiscard]] DeviceTable device_table(const Device& device, std::string_view date);

[[nodiscard]] core::json::Value device_table_json(const DeviceTable& table);
// An absent capability keeps the default of Capabilities; an unknown name is an error.
[[nodiscard]] bool read_device_table(const core::json::Value& v, DeviceTable& out, std::string& error);
// The tables of a file as start_devices.json: `text` as a whole, and the text of such a file.
[[nodiscard]] bool parse_device_tables(std::string_view text, std::vector<DeviceTable>& out, std::string& error);
[[nodiscard]] std::string device_tables_text(std::span<const DeviceTable> tables);

// engine/rhi/data/start_devices.json, compiled in: the devices whose programs the engine brings, asked for with a shader code.
[[nodiscard]] std::string_view engine_device_tables_text() noexcept;
[[nodiscard]] bool engine_device_tables(ShaderCode code, std::vector<DeviceTable>& out, std::string& error);

// A built-in name or a file from rhi-info --table, with one entry for the native shader code.
[[nodiscard]] bool census_device_table(std::string_view source, DeviceTable& out, std::string& error);

// What decides a renderer's programs and is another at `device` than at the device of `table`, by name: a flag either way, a limit only where the
// device has less, a format whose usages the device lacks or adds. Empty: the device draws with the programs of the table.
[[nodiscard]] std::vector<std::string> table_differences(const DeviceTable& table, const DeviceTable& device);
// Those against the table that differs least, and which one it is.
struct TableMatch {
    std::string device;  // the table's device name; empty: no table for this shader code
    std::vector<std::string> differences;
};
[[nodiscard]] TableMatch closest_table(std::span<const DeviceTable> tables, const DeviceTable& device);

}  // namespace jage::rhi
