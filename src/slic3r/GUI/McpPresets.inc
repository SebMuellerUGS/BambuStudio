// Printer preset editing for the native MCP server.
//
// Adds three methods on top of the process-only settings tools:
//   printer.settings.get    read the edited printer preset (G-code blocks and other keys)
//   printer.settings.update change keys of the edited printer preset, like typing in the Printer tab;
//                           nothing is written to disk, the preset only becomes "modified"
//   preset.save             save the edited printer, process or filament preset as a user preset;
//                           an existing user preset is copied to <data_dir>/mcp_backups first
//
// Included from McpTools.cpp inside its anonymous namespace.

const std::set<std::string>& mcp_printer_blocked_keys() {
    // Identity, inheritance and print host credentials stay out of reach.
    static const std::set<std::string> keys = {
        "inherits", "name", "from", "setting_id", "base_id", "version", "instantiation",
        "printer_settings_id", "printer_model", "printer_variant", "printer_technology",
        "host_type", "print_host", "print_host_webui", "printhost_apikey", "printhost_cafile",
        "printhost_port", "printhost_authorization_type", "printhost_user", "printhost_password",
        "printhost_ssl_ignore_revoke", "compatible_printers", "compatible_printers_condition",
        "compatible_prints", "compatible_prints_condition"};
    return keys;
}

constexpr std::size_t mcp_printer_value_limit = 131072;

Tab& mcp_printer_tab() {
    auto* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
    if (!tab || !tab->get_config()) throw RpcError("BUSY", "Printer settings are unavailable");
    return *tab;
}

Json mcp_preset_identity(const PresetCollection& collection) {
    const auto& edited = collection.get_edited_preset();
    const auto& selected = collection.get_selected_preset();
    Json dirty = Json::array();
    for (const auto& key : collection.current_dirty_options()) dirty.push_back(key);
    return Json{{"preset", edited.name},
                {"selectedPreset", selected.name},
                {"isSystem", selected.is_system},
                {"isUser", selected.is_user()},
                {"isProjectEmbedded", selected.is_project_embedded},
                {"isModified", collection.current_is_dirty()},
                {"modifiedKeys", dirty}};
}

Json mcp_printer_settings_get(Plater&, const Json& params) {
    auto& collection = wxGetApp().preset_bundle->printers;
    const DynamicPrintConfig& config = *mcp_printer_tab().get_config();
    Json result = mcp_preset_identity(collection);
    Json values = Json::object();
    if (params.contains("keys")) {
        require(params["keys"].is_array() && !params["keys"].empty() && params["keys"].size() <= 200, "keys must list 1 to 200 setting names");
        for (const auto& key_json : params["keys"]) {
            require(key_json.is_string(), "Setting names must be strings");
            const auto key = key_json.get<std::string>();
            require(config.has(key), "Unknown printer setting; call printer_settings_get without keys to list them");
            values[key] = config.opt_serialize(key);
        }
    } else {
        // Without a filter: every G-code block, the most common reason to read printer settings.
        for (const auto& key : config.keys())
            if (boost::algorithm::ends_with(key, "_gcode")) values[key] = config.opt_serialize(key);
    }
    Json keys = Json::array();
    for (const auto& key : config.keys())
        if (!mcp_printer_blocked_keys().count(key)) keys.push_back(key);
    result["values"] = values;
    result["writableKeys"] = keys;
    result["encoding"] = "native serialized strings";
    return result;
}

Json mcp_printer_settings_update(Plater& plater, const Json& params) {
    auto& collection = wxGetApp().preset_bundle->printers;
    const auto expected = text(params, "expectedPreset");
    if (collection.get_edited_preset().name != expected)
        throw RpcError("STALE_REFERENCE", "The selected printer preset changed; read printer_settings_get again");
    require(params.contains("values") && params["values"].is_object() && !params["values"].empty() && params["values"].size() <= 50,
            "Provide 1 to 50 printer settings in values");
    auto& tab = mcp_printer_tab();
    DynamicPrintConfig candidate(*tab.get_config());
    auto full = wxGetApp().preset_bundle->full_config_secure();
    for (auto it = params["values"].begin(); it != params["values"].end(); ++it) {
        const auto& key = it.key();
        require(!mcp_printer_blocked_keys().count(key), "This printer setting cannot be changed through MCP");
        require(candidate.has(key), "Unknown printer setting; call printer_settings_get without keys to list them");
        require(it.value().is_string(), "Printer setting values must be native serialized strings");
        const auto value = it.value().get<std::string>();
        require(value.size() <= mcp_printer_value_limit && value.find('\0') == std::string::npos, "Printer setting value is too long or invalid");
        try {
            candidate.set_deserialize_strict(key, value);
            full.set_deserialize_strict(key, value);
        } catch (const std::exception& e) {
            throw RpcError("INVALID_PARAMS", std::string("Native parser rejected ") + key + ": " + e.what());
        }
    }
    const auto errors = full.validate();
    if (!errors.empty())
        throw RpcError("INVALID_PARAMS", "Native configuration validation failed: " + errors.begin()->first + ": " + errors.begin()->second);
    plater.take_snapshot("MCP update printer settings");
    tab.load_config(candidate);
    plater.on_config_change(wxGetApp().preset_bundle->full_config_secure());
    plater.update_project_dirty_from_presets();
    Json result = mcp_preset_identity(collection);
    Json updated = Json::array();
    for (auto it = params["values"].begin(); it != params["values"].end(); ++it) updated.push_back(it.key());
    result["updatedKeys"] = updated;
    result["saved"] = false;
    result["hint"] = "The preset is modified but not saved. Call preset_save to keep it, otherwise the change is lost when another preset is selected.";
    return result;
}

std::string mcp_backup_preset_file(const Preset& preset) {
    if (preset.file.empty() || !boost::filesystem::exists(preset.file)) return {};
    const auto stamp = boost::posix_time::to_iso_string(boost::posix_time::second_clock::local_time());
    const boost::filesystem::path dir = boost::filesystem::path(data_dir()) / "mcp_backups" / stamp;
    boost::filesystem::create_directories(dir);
    const boost::filesystem::path source(preset.file);
    const auto target = dir / source.filename();
    boost::filesystem::copy_file(source, target, boost::filesystem::copy_options::overwrite_existing);
    const auto info = source.parent_path() / (source.stem().string() + ".info");
    if (boost::filesystem::exists(info))
        boost::filesystem::copy_file(info, dir / info.filename(), boost::filesystem::copy_options::overwrite_existing);
    return target.string();
}

Json mcp_preset_save(Plater& plater, const Json& params) {
    const auto kind = text(params, "kind");
    const auto name = text(params, "name");
    const auto expected = text(params, "expectedPreset");
    const bool overwrite = flag(params, "overwrite");
    auto& bundle = *wxGetApp().preset_bundle;
    PresetCollection* collection = nullptr;
    Preset::Type type;
    if (kind == "printer") { collection = &bundle.printers; type = Preset::TYPE_PRINTER; }
    else if (kind == "process") { collection = &bundle.prints; type = Preset::TYPE_PRINT; }
    else if (kind == "filament") { collection = &bundle.filaments; type = Preset::TYPE_FILAMENT; }
    else throw RpcError("INVALID_PARAMS", "kind must be printer, process or filament");
    require(name.size() <= 128 && name.find_first_of("<>:\"/\\|?*") == std::string::npos && name.front() != ' ' && name.back() != ' ',
            "Preset name is too long or contains characters a file name cannot hold");
    if (collection->get_edited_preset().name != expected)
        throw RpcError("STALE_REFERENCE", "The edited preset changed; read the preset again");
    if (collection->get_edited_preset().is_project_embedded)
        throw RpcError("INTERACTION_REQUIRED", "This preset is embedded in the 3MF project; save it in Bambu Studio");
    auto* tab = wxGetApp().get_tab(type);
    if (!tab) throw RpcError("BUSY", "Native preset tab is unavailable");
    std::string backup;
    if (const Preset* existing = collection->find_preset(name, false)) {
        if (existing->is_system || existing->is_default)
            throw RpcError("INVALID_PARAMS", "A system preset has this name; choose a name for a user preset");
        if (existing->is_project_embedded)
            throw RpcError("INVALID_PARAMS", "A preset embedded in the project has this name; choose another name");
        if (!overwrite)
            throw RpcError("CONFLICT", "A user preset with this name exists; pass overwrite=true to replace it (a backup copy is kept)");
        try {
            backup = mcp_backup_preset_file(*existing);
        } catch (const std::exception& e) {
            throw RpcError("NATIVE_ERROR", std::string("Backup of the existing preset failed, nothing was saved: ") + e.what());
        }
    }
    tab->save_preset(name);
    const Preset* saved = collection->find_preset(name, false);
    if (!saved || collection->get_selected_preset().name != name)
        throw RpcError("NATIVE_ERROR", "Bambu Studio did not save the preset");
    plater.update_project_dirty_from_presets();
    Json result = mcp_preset_identity(*collection);
    result["kind"] = kind;
    result["saved"] = true;
    result["file"] = saved->file;
    if (!backup.empty()) result["backup"] = backup;
    return result;
}

void register_presets_handlers(std::map<std::string, Handler>& handlers) {
    handlers.emplace("printer.settings.get", mcp_printer_settings_get);
    handlers.emplace("printer.settings.update", mcp_printer_settings_update);
    handlers.emplace("preset.save", mcp_preset_save);
}
