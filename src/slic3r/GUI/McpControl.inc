// Background control extensions for the native MCP server (fork "mcp-p3c").
//
// Everything here works without the mouse, the same way as the matching place in the Bambu Studio window:
//   process.settings.get / .update    every setting of the Process tab (not only the short legacy list)
//   filament.settings.get / .update   settings of the filament preset used by one filament slot
//   filament.slots.get                slots, colours, presets and the filament -> extruder / tool assignment
//   filament.slot.add / .delete / .update   add or remove a slot, change its colour
//   filament.map.set                  fixed filament -> extruder / PrintTool assignment per plate
//   support.paint_region              paint support enforcers or blockers by box, height band or overhang angle
//   preview.render                    PNG of the sliced toolpaths (one layer, or all layers from top / front / iso)
//   project.backup                    copy of the open project into <data_dir>/mcp_backups/projects
//
// Included from McpTools.cpp inside its anonymous namespace, after McpPreview.inc and McpPresets.inc.

// ---------------------------------------------------------------------------------------------------------------
// Shared helpers
// ---------------------------------------------------------------------------------------------------------------

[[noreturn]] void mcp_fail(const char* code, const std::string& message) { throw RpcError(code, message); }

Tab& mcp_control_tab(Preset::Type type) {
    auto* tab = wxGetApp().get_tab(type);
    if (!tab || !tab->get_config()) mcp_fail("BUSY", "Native settings tab is unavailable");
    return *tab;
}

Json mcp_config_values(const DynamicPrintConfig& config, const Json& params, const std::set<std::string>& blocked, const char* kind) {
    Json values = Json::object();
    if (params.contains("keys")) {
        require(params["keys"].is_array() && !params["keys"].empty() && params["keys"].size() <= 400, "keys must list 1 to 400 setting names");
        for (const auto& key_json : params["keys"]) {
            require(key_json.is_string(), "Setting names must be strings");
            const auto key = key_json.get<std::string>();
            if (!config.has(key)) mcp_fail("INVALID_PARAMS", std::string("Unknown ") + kind + " setting: " + key);
            values[key] = config.opt_serialize(key);
        }
    } else {
        for (const auto& key : config.keys())
            if (!blocked.count(key)) values[key] = config.opt_serialize(key);
    }
    return values;
}

// Applies values to a copy of the tab config, validates the whole effective configuration natively and loads it
// into the tab exactly like typing in the settings page. Nothing is saved to disk.
void mcp_apply_tab_values(Plater& plater, Tab& tab, const Json& params, const std::set<std::string>& blocked, const char* kind,
                          std::size_t value_limit) {
    require(params.contains("values") && params["values"].is_object() && !params["values"].empty() && params["values"].size() <= 100,
            "Provide 1 to 100 settings in values");
    DynamicPrintConfig candidate(*tab.get_config());
    auto full = wxGetApp().preset_bundle->full_config_secure();
    for (auto it = params["values"].begin(); it != params["values"].end(); ++it) {
        const auto& key = it.key();
        if (blocked.count(key)) mcp_fail("INVALID_PARAMS", std::string("This ") + kind + " setting cannot be changed through MCP: " + key);
        if (!candidate.has(key)) mcp_fail("INVALID_PARAMS", std::string("Unknown ") + kind + " setting: " + key);
        require(it.value().is_string(), "Setting values must be native serialized strings");
        const auto value = it.value().get<std::string>();
        require(value.size() <= value_limit && value.find('\0') == std::string::npos, "Setting value is too long or invalid");
        try {
            candidate.set_deserialize_strict(key, value);
            full.set_deserialize_strict(key, value);
        } catch (const std::exception& e) {
            mcp_fail("INVALID_PARAMS", std::string("Native parser rejected ") + key + ": " + e.what());
        }
    }
    const auto errors = full.validate();
    if (!errors.empty())
        mcp_fail("INVALID_PARAMS", "Native configuration validation failed: " + errors.begin()->first + ": " + errors.begin()->second);
    plater.take_snapshot(std::string("MCP update ") + kind + " settings");
    tab.load_config(candidate);
    plater.on_config_change(wxGetApp().preset_bundle->full_config_secure());
    plater.update_project_dirty_from_presets();
}

Json mcp_updated_keys(const Json& params) {
    Json updated = Json::array();
    for (auto it = params["values"].begin(); it != params["values"].end(); ++it) updated.push_back(it.key());
    return updated;
}

// ---------------------------------------------------------------------------------------------------------------
// Process settings (all keys of the Process tab)
// ---------------------------------------------------------------------------------------------------------------

const std::set<std::string>& mcp_process_blocked_keys() {
    // Identity and inheritance stay out of reach; post_process would run arbitrary programs on G-code export.
    static const std::set<std::string> keys = {"inherits", "name", "from", "setting_id", "base_id", "version", "instantiation",
        "print_settings_id", "compatible_printers", "compatible_printers_condition", "post_process"};
    return keys;
}

Json mcp_process_settings_get(Plater&, const Json& params) {
    auto& collection = wxGetApp().preset_bundle->prints;
    const DynamicPrintConfig& config = *mcp_control_tab(Preset::TYPE_PRINT).get_config();
    Json result = mcp_preset_identity(collection);
    result["values"] = mcp_config_values(config, params, mcp_process_blocked_keys(), "process");
    result["blockedKeys"] = mcp_process_blocked_keys();
    result["encoding"] = "native serialized strings";
    return result;
}

Json mcp_process_settings_update(Plater& plater, const Json& params) {
    auto& collection = wxGetApp().preset_bundle->prints;
    if (collection.get_edited_preset().name != text(params, "expectedPreset"))
        mcp_fail("STALE_REFERENCE", "The selected process preset changed; read process_settings_get again");
    mcp_apply_tab_values(plater, mcp_control_tab(Preset::TYPE_PRINT), params, mcp_process_blocked_keys(), "process", 65536);
    Json result = mcp_preset_identity(collection);
    result["updatedKeys"] = mcp_updated_keys(params);
    result["saved"] = false;
    result["hint"] = "The process preset is modified but not saved. Call preset_save with kind=process to keep it as a user preset.";
    return result;
}

// Keys an object or a part may override (Object list -> right click -> Add settings in the window).
bool mcp_object_overridable(const std::string& key) {
    if (mcp_process_blocked_keys().count(key)) return false;
    static const PrintObjectConfig object_defaults;
    static const PrintRegionConfig region_defaults;
    return object_defaults.option(key) != nullptr || region_defaults.option(key) != nullptr;
}

// ---------------------------------------------------------------------------------------------------------------
// Filament settings of one slot
// ---------------------------------------------------------------------------------------------------------------

const std::set<std::string>& mcp_filament_blocked_keys() {
    static const std::set<std::string> keys = {"inherits", "name", "from", "setting_id", "base_id", "version", "instantiation",
        "filament_settings_id", "filament_id", "compatible_printers", "compatible_printers_condition", "compatible_prints",
        "compatible_prints_condition"};
    return keys;
}

int mcp_filament_slot(const Json& params, const char* key = "filamentIndex") {
    return index(params, key, wxGetApp().preset_bundle->filament_presets.size());
}

std::string mcp_slot_colour(std::size_t slot) {
    const auto* colours = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    return colours && slot < colours->values.size() ? colours->values[slot] : std::string();
}

Json mcp_filament_settings_get(Plater&, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const int slot = mcp_filament_slot(params);
    const auto& name = bundle.filament_presets[slot];
    auto& collection = bundle.filaments;
    const Preset* preset = collection.find_preset(name, false);
    if (!preset) mcp_fail("NATIVE_ERROR", "The preset of this filament slot is not loaded");
    const bool in_tab = collection.get_edited_preset().name == name;
    const DynamicPrintConfig& config = in_tab ? collection.get_edited_preset().config : preset->config;
    return Json{{"filamentIndex", slot}, {"preset", name}, {"colour", mcp_slot_colour(slot)},
        {"isSystem", preset->is_system}, {"isUser", preset->is_user()}, {"openInFilamentTab", in_tab},
        {"isModified", in_tab && collection.current_is_dirty()},
        {"values", mcp_config_values(config, params, mcp_filament_blocked_keys(), "filament")},
        {"encoding", "native serialized strings"},
        {"note", "A filament preset can be used by several slots; a change applies to every slot that uses it."}};
}

Json mcp_filament_settings_update(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const int slot = mcp_filament_slot(params);
    const std::string name = bundle.filament_presets[slot];
    if (name != text(params, "expectedPreset"))
        mcp_fail("STALE_REFERENCE", "This slot uses another filament preset now; read filament_settings_get again");
    auto& collection = bundle.filaments;
    auto& tab = mcp_control_tab(Preset::TYPE_FILAMENT);
    if (collection.get_edited_preset().name != name) {
        if (collection.current_is_dirty())
            mcp_fail("INTERACTION_REQUIRED", "Filament preset '" + collection.get_edited_preset().name +
                "' has unsaved changes; save it with preset_save (kind=filament) before editing another filament");
        // Same order as the cog button next to a filament slot in the window.
        if (!tab.select_preset(name)) mcp_fail("NATIVE_ERROR", "Bambu Studio could not open this filament preset");
    }
    if (auto* combo = tab.get_combo_box()) combo->set_filament_idx(slot);
    if (collection.get_edited_preset().name != name) mcp_fail("NATIVE_ERROR", "The filament tab did not switch to this preset");
    mcp_apply_tab_values(plater, tab, params, mcp_filament_blocked_keys(), "filament", 131072);
    Json result = mcp_preset_identity(collection);
    result["filamentIndex"] = slot;
    result["updatedKeys"] = mcp_updated_keys(params);
    result["saved"] = false;
    result["hint"] = "The filament preset is modified but not saved. Call preset_save with kind=filament to keep it as a user preset.";
    return result;
}

// ---------------------------------------------------------------------------------------------------------------
// Filament slots and filament -> extruder / tool assignment
// ---------------------------------------------------------------------------------------------------------------

const std::vector<std::pair<std::string, FilamentMapMode>>& mcp_map_modes() {
    static const std::vector<std::pair<std::string, FilamentMapMode>> modes = {
        {"auto_flush", fmmAutoForFlush}, {"auto_match", fmmAutoForMatch}, {"auto_quality", fmmAutoForQuality},
        {"manual", fmmManual}, {"nozzle_manual", fmmNozzleManual}, {"default", fmmDefault}};
    return modes;
}

std::string mcp_map_mode_name(FilamentMapMode mode) {
    for (const auto& [name, value] : mcp_map_modes()) if (value == mode) return name;
    return "unknown";
}

template<class Option> Json mcp_option_values(const ConfigBase& config, const char* key) {
    Json values = Json::array();
    if (const auto* option = config.option<Option>(key)) for (const auto& value : option->values) values.push_back(value);
    return values;
}

Json mcp_machine_tools(const DynamicPrintConfig& full) {
    const bool single_ext_multi = is_single_ext_multi_nozzle(full);
    const auto* nozzle_diameters = full.option<ConfigOptionFloats>("nozzle_diameter");
    Json machine = {{"extruderCount", nozzle_diameters ? nozzle_diameters->values.size() : 0},
        {"singleExtruderMultiNozzle", single_ext_multi},
        {"multiNozzleDiameterMode", multi_nozzle_diameter_mode_enabled(wxGetApp().preset_bundle->project_config)},
        {"extruderMaxNozzleCount", mcp_option_values<ConfigOptionIntsNullable>(full, "extruder_max_nozzle_count")},
        {"toolNozzleDiameters", mcp_option_values<ConfigOptionFloatsNullable>(full, "extruder_nozzle_diameter")},
        {"toolNozzleVolumeTypes", mcp_option_values<ConfigOptionIntsNullable>(full, "extruder_nozzle_volume_type")}};
    if (single_ext_multi) machine["amsToolIndex"] = get_effective_ams_nozzle_idx_for_active_diameter(full) + 1;
    return machine;
}

Json mcp_plate_map_state(PartPlate& plate) {
    const auto& project = wxGetApp().preset_bundle->project_config;
    bool global_mode = false, global_map = false;
    const auto mode = plate.get_real_filament_map_mode(project, &global_mode);
    Json maps = Json::array(), nozzles = Json::array(), volumes = Json::array();
    for (int value : plate.get_real_filament_maps(project, &global_map)) maps.push_back(value);
    for (int value : plate.get_filament_nozzle_maps()) nozzles.push_back(value + 1);
    for (int value : plate.get_real_filament_volume_maps(project)) volumes.push_back(value);
    return {{"plateIndex", plate.get_index()}, {"mode", mcp_map_mode_name(mode)}, {"modeFromProject", global_mode},
        {"filamentMap", maps}, {"filamentMapUnit", "1-based extruder per filament"},
        {"nozzleMap", nozzles}, {"nozzleMapUnit", "1-based tool (physical nozzle) per filament; empty when not set"},
        {"volumeMap", volumes}};
}

Json mcp_filament_slots_get(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const auto& project = bundle.project_config;
    const auto full = bundle.full_config_secure();
    const auto* types = project.option<ConfigOptionStrings>("filament_type");
    const auto* diameters = project.option<ConfigOptionStrings>("filament_diameter_map");
    Json slots = Json::array();
    const auto physical = plater.sidebar().combos_filament().size();
    for (std::size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        const Preset* preset = bundle.filaments.find_preset(bundle.filament_presets[i], false);
        Json slot = {{"filamentIndex", i}, {"preset", bundle.filament_presets[i]}, {"colour", mcp_slot_colour(i)},
            {"physical", i < physical}, {"usedByModel", i < physical && plater.sidebar().is_filament_referenced(i)}};
        if (preset) slot["type"] = preset->config.opt_string("filament_type", 0u);
        else if (types && i < types->values.size()) slot["type"] = types->values[i];
        if (diameters && i < diameters->values.size()) slot["selectedNozzleDiameter"] = diameters->values[i];
        slots.push_back(std::move(slot));
    }
    auto& plates = plater.get_partplate_list();
    const int plate_index = params.contains("plateIndex") ? index(params, "plateIndex", plates.get_plate_count()) : plates.get_curr_plate_index();
    return {{"slots", slots}, {"maxPhysicalSlots", MAX_PHYSICAL_FILAMENT_COUNT}, {"machine", mcp_machine_tools(full)},
        {"assignment", mcp_plate_map_state(*plates.get_plate(plate_index))},
        {"hint", "Change a slot's preset with preset_select (kind=filament, slot). Object filaments: filament_assign."}};
}

std::string mcp_normalized_colour(const Json& params) {
    const auto colour = text(params, "colour");
    static const std::regex pattern("^#[0-9A-Fa-f]{6}$");
    require(std::regex_match(colour, pattern), "colour must look like #RRGGBB");
    wxColour parsed(wxString::FromUTF8(colour));
    require(parsed.IsOk(), "colour is not a valid colour");
    return parsed.GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
}

Json mcp_filament_slot_add(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const auto colour = mcp_normalized_colour(params);
    std::string preset_name;
    if (params.contains("presetName")) {
        preset_name = text(params, "presetName");
        const Preset* preset = bundle.filaments.find_preset(preset_name, false);
        if (!preset || !preset->is_visible || !preset->is_compatible)
            mcp_fail("INVALID_PARAMS", "Filament preset is unknown, hidden or not compatible with the selected printer; see preset_list");
    }
    const auto before = bundle.filament_presets.size();
    require(plater.sidebar().combos_filament().size() < MAX_PHYSICAL_FILAMENT_COUNT, "The maximum number of filament slots is reached");
    plater.sidebar().add_custom_filament(wxColour(wxString::FromUTF8(colour)), preset_name);
    if (bundle.filament_presets.size() <= before)
        mcp_fail("NATIVE_ERROR", "Bambu Studio did not add the filament slot (limit reached or a G-code 3MF is open)");
    const std::size_t added = plater.sidebar().combos_filament().size() - 1;
    plater.update_project_dirty_from_presets();
    return {{"filamentIndex", added}, {"preset", bundle.filament_presets[added]}, {"colour", mcp_slot_colour(added)},
        {"slotCount", bundle.filament_presets.size()}};
}

Json mcp_filament_slot_delete(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const auto physical = plater.sidebar().combos_filament().size();
    const int slot = index(params, "filamentIndex", physical);
    require(physical > 1, "The last filament slot cannot be deleted");
    int replacement = -1;
    if (params.contains("replaceWith")) {
        replacement = index(params, "replaceWith", physical);
        require(replacement != slot, "replaceWith must name another slot");
    }
    if (plater.sidebar().is_filament_referenced(slot) && replacement < 0 && !flag(params, "allowReferenced"))
        mcp_fail("CONFLICT", "Objects use this filament; pass replaceWith (slot that takes over) or allowReferenced=true");
    const auto before = bundle.filament_presets.size();
    plater.sidebar().delete_filament(std::size_t(slot), replacement, false);
    if (bundle.filament_presets.size() >= before) mcp_fail("NATIVE_ERROR", "Bambu Studio did not delete the filament slot");
    return {{"deleted", slot}, {"replacedBy", replacement}, {"slotCount", bundle.filament_presets.size()},
        {"note", "Slot numbers after the deleted slot moved down by one."}};
}

Json mcp_filament_slot_update(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const int slot = mcp_filament_slot(params);
    const auto colour = mcp_normalized_colour(params);
    DynamicPrintConfig changed = bundle.project_config;
    auto set_string = [&](const char* key, const std::string& value) {
        if (auto* option = changed.option<ConfigOptionStrings>(key))
            if (std::size_t(slot) < option->values.size()) option->values[slot] = value;
    };
    set_string("filament_colour", colour);
    set_string("filament_multi_colour", colour);
    set_string("filament_colour_type", "1");
    plater.take_snapshot("MCP change filament colour");
    // Same path as the colour picker of a filament slot in the window.
    wxGetApp().get_tab(Preset::TYPE_PRINTER)->load_config(changed);
    plater.on_config_change(changed);
    plater.sidebar().update_presets(Preset::TYPE_FILAMENT);
    plater.update_project_dirty_from_presets();
    return {{"filamentIndex", slot}, {"colour", mcp_slot_colour(slot)}};
}

Json mcp_filament_map_set(Plater& plater, const Json& params) {
    auto& bundle = *wxGetApp().preset_bundle;
    const auto full = bundle.full_config_secure();
    const std::size_t filaments = bundle.filament_presets.size();
    FilamentMapMode mode = fmmDefault;
    bool known = false;
    const auto mode_name = text(params, "mode");
    for (const auto& [name, value] : mcp_map_modes()) if (name == mode_name) { mode = value; known = true; }
    require(known, "Unknown assignment mode");
    auto read_list = [&](const char* key, std::size_t maximum) {
        std::vector<int> values;
        if (!params.contains(key)) return values;
        require(params[key].is_array() && params[key].size() == filaments, "Assignment lists need one entry per filament slot");
        for (const auto& entry : params[key]) {
            require(entry.is_number_integer() && entry.get<long long>() >= 1 && entry.get<unsigned long long>() <= maximum,
                    "Assignment entry is outside the printer's extruders or tools");
            values.push_back(entry.get<int>());
        }
        return values;
    };
    const auto* nozzle_diameters = full.option<ConfigOptionFloats>("nozzle_diameter");
    const auto* tool_diameters = full.option<ConfigOptionFloatsNullable>("extruder_nozzle_diameter");
    const std::size_t extruders = nozzle_diameters ? nozzle_diameters->values.size() : 1;
    const std::size_t tools = tool_diameters ? tool_diameters->values.size() : 0;
    const auto filament_map = read_list("filamentMap", extruders);
    const auto nozzle_map = read_list("nozzleMap", (tools > 0 ? tools : std::size_t(1)));
    const bool manual = mode == fmmManual || mode == fmmNozzleManual;
    require(manual || (filament_map.empty() && nozzle_map.empty()), "filamentMap and nozzleMap are only used with mode manual or nozzle_manual");
    require(!manual || !filament_map.empty() || !nozzle_map.empty(), "Manual modes need filamentMap or nozzleMap");
    require(nozzle_map.empty() || tools > 0, "This printer has no individually addressable tools; use filamentMap");
    const bool single_ext_multi = is_single_ext_multi_nozzle(full);

    Json warnings = Json::array();
    if (!nozzle_map.empty() && tool_diameters) {
        const auto* selected = bundle.project_config.option<ConfigOptionStrings>("filament_diameter_map");
        for (std::size_t i = 0; i < filaments; ++i) {
            const double tool_d = tool_diameters->values[nozzle_map[i] - 1];
            double wanted = nozzle_diameters && !nozzle_diameters->values.empty() ? nozzle_diameters->values.front() : 0;
            if (selected && i < selected->values.size() && !selected->values[i].empty()) wanted = std::atof(selected->values[i].c_str());
            if (wanted > 0 && std::abs(tool_d - wanted) > 1e-3)
                warnings.push_back("Filament " + std::to_string(i + 1) + " is mapped to tool " + std::to_string(nozzle_map[i]) +
                    " with a " + format_diameter_to_str(tool_d) + " mm nozzle, but prints with " + format_diameter_to_str(wanted) + " mm");
        }
    }
    if (single_ext_multi && mode == fmmManual && !nozzle_map.empty())
        warnings.push_back("On this printer mode=manual only separates the AMS tool from the fixed tools; use nozzle_manual for an exact tool per filament");

    auto& plates = plater.get_partplate_list();
    std::vector<PartPlate*> targets;
    if (flag(params, "allPlates")) {
        require(!params.contains("plateIndex"), "Use either plateIndex or allPlates");
        targets = plates.get_plate_list();
    } else {
        check_plate_revision(plater, params);
        targets.push_back(plates.get_plate(index(params, "plateIndex", plates.get_plate_count())));
    }
    for (auto* plate : targets) require(!plate->is_locked(), "Unlock the plate before changing its filament assignment");

    plater.take_snapshot("MCP set filament assignment");
    for (auto* plate : targets) {
        // The mode first: switching the mode clears the stored maps.
        plate->set_filament_map_mode(mode);
        if (!manual) continue;
        if (!filament_map.empty()) plate->set_filament_maps(filament_map);
        else if (single_ext_multi) plate->set_filament_maps(std::vector<int>(filaments, 1));
        if (!nozzle_map.empty()) {
            std::vector<int> zero_based;
            for (int value : nozzle_map) zero_based.push_back(value - 1);
            plate->set_filament_nozzle_maps(zero_based);
        }
        plate->update_slice_result_valid_state(false);
    }
    refresh(plater);
    Json result = Json::array();
    for (auto* plate : targets) result.push_back(mcp_plate_map_state(*plate));
    return {{"plates", result}, {"warnings", warnings},
        {"hint", "Slice and check preview_get_toolpaths (extruderId) or preview_render colorBy=filament to confirm the tools."}};
}

// ---------------------------------------------------------------------------------------------------------------
// Support painting by region
// ---------------------------------------------------------------------------------------------------------------

Json mcp_support_paint_region(Plater& plater, const Json& params) {
    const int oi = object_index(plater, params);
    auto& object = *plater.model().objects[oi];
    advanced_unlocked(plater, oi);
    advanced_budget(object, 1000000);
    require(!object.instances.empty(), "Object has no instance");
    const auto mode = text(params, "mode");
    const EnforcerBlockerType state = mode == "enforce" ? EnforcerBlockerType::ENFORCER :
        mode == "block" ? EnforcerBlockerType::BLOCKER : EnforcerBlockerType::NONE;
    require(mode == "enforce" || mode == "block" || mode == "erase", "mode must be enforce, block or erase");

    const bool has_box = params.contains("box"), has_z = params.contains("zMin") || params.contains("zMax"),
               has_angle = params.contains("overhangAngle");
    require(has_box || has_z || has_angle || flag(params, "wholeObject"),
            "Give box, zMin/zMax, overhangAngle or wholeObject=true to say where to paint");
    Vec3d box_min = Vec3d::Constant(-1e9), box_max = Vec3d::Constant(1e9);
    if (has_box) {
        const auto& box = params["box"];
        require(box.is_object() && box.contains("min") && box.contains("max"), "box needs min and max");
        for (int c = 0; c < 3; ++c) {
            box_min[c] = box["min"].at(c).get<double>();
            box_max[c] = box["max"].at(c).get<double>();
            require(std::isfinite(box_min[c]) && std::isfinite(box_max[c]) && box_min[c] <= box_max[c], "box min must not exceed max");
        }
    }
    const double z_min = params.contains("zMin") ? params["zMin"].get<double>() : -1e9;
    const double z_max = params.contains("zMax") ? params["zMax"].get<double>() : 1e9;
    require(z_min <= z_max, "zMin must not exceed zMax");
    const double angle = has_angle ? params["overhangAngle"].get<double>() : 90.0;
    require(angle >= 0 && angle <= 90, "overhangAngle must be 0 to 90 degrees");
    const bool exclude_bed = flag(params, "excludeBedContact", true);

    std::vector<ModelVolume*> volumes;
    if (params.contains("volumeId")) volumes.push_back(&advanced_volume(object, params));
    else for (auto* volume : object.volumes) if (volume->is_model_part()) volumes.push_back(volume);
    require(!volumes.empty(), "The object has no printable part");
    for (auto* volume : volumes) require(volume->is_model_part(), "Painting requires a printable part");

    const Transform3d instance = object.instances.front()->get_transformation().get_matrix();
    const double bed_z = object.instance_bounding_box(0).min.z();
    const double down_cos = std::cos(angle * PI / 180.0);   // surface within `angle` of horizontal, facing down

    plater.take_snapshot("MCP paint support region");
    Json painted = Json::array();
    std::size_t total = 0;
    for (auto* volume : volumes) {
        const Transform3d world = instance * volume->get_matrix();
        const auto& its = volume->mesh().its;
        TriangleSelector selector(volume->mesh());
        selector.deserialize(volume->supported_facets.get_data());
        std::size_t count = 0;
        for (std::size_t f = 0; f < its.indices.size(); ++f) {
            const auto& tri = its.indices[f];
            const Vec3d a = world * its.vertices[tri[0]].cast<double>();
            const Vec3d b = world * its.vertices[tri[1]].cast<double>();
            const Vec3d c = world * its.vertices[tri[2]].cast<double>();
            const Vec3d centre = (a + b + c) / 3.0;
            if ((centre.array() < box_min.array()).any() || (centre.array() > box_max.array()).any()) continue;
            if (centre.z() < z_min || centre.z() > z_max) continue;
            const Vec3d normal = (b - a).cross(c - a);
            const double length = normal.norm();
            if (length <= 0) continue;
            if (has_angle && -(normal.z() / length) < down_cos) continue;
            if (exclude_bed && state == EnforcerBlockerType::ENFORCER &&
                (std::max)({a.z(), b.z(), c.z()}) <= bed_z + 0.05) continue;
            selector.set_facet(int(f), state);
            ++count;
        }
        if (count > 0) volume->supported_facets.set(selector);
        total += count;
        painted.push_back({{"volumeId", reference_id(volume->id().id)}, {"faceCount", count},
            {"meshRevision", advanced_revision(*volume)}});
    }
    advanced_refresh(plater, oi);
    const auto full = wxGetApp().preset_bundle->full_config_secure();
    return {{"mode", mode}, {"faceCount", total}, {"volumes", painted},
        {"supportEnabled", full.has("enable_support") ? full.opt_bool("enable_support") : false},
        {"coordinates", "world millimetres of the first instance, bed surface at z=0"},
        {"hint", total == 0 ? "No face matched; check the region with object_inspect" :
            "Painted enforcers need supports enabled (enable_support) to print; re-slice to see the result."}};
}

// ---------------------------------------------------------------------------------------------------------------
// Picture of the sliced toolpaths
// ---------------------------------------------------------------------------------------------------------------

wxColour mcp_role_colour(ExtrusionRole role) {
    switch (role) {
    case erPerimeter: return wxColour(255, 230, 77);
    case erExternalPerimeter: return wxColour(255, 125, 56);
    case erOverhangPerimeter: return wxColour(31, 31, 255);
    case erInternalInfill: return wxColour(176, 48, 41);
    case erSolidInfill: return wxColour(150, 84, 204);
    case erFloatingVerticalShell: return wxColour(130, 110, 220);
    case erTopSolidInfill: return wxColour(240, 64, 64);
    case erBottomSurface: return wxColour(102, 92, 199);
    case erIroning: return wxColour(255, 140, 105);
    case erBridgeInfill: return wxColour(77, 128, 186);
    case erGapFill: return wxColour(255, 255, 255);
    case erSkirt: return wxColour(0, 135, 110);
    case erBrim: return wxColour(0, 160, 130);
    case erSupportMaterial: return wxColour(0, 200, 0);
    case erSupportMaterialInterface: return wxColour(0, 120, 0);
    case erSupportTransition: return wxColour(150, 230, 150);
    case erSupportIroning: return wxColour(140, 200, 140);
    case erWipeTower: return wxColour(179, 227, 171);
    case erFlush: return wxColour(200, 200, 120);
    default: return wxColour(120, 120, 120);
    }
}

wxColour mcp_filament_colour(unsigned extruder) {
    wxColour colour(wxString::FromUTF8(mcp_slot_colour(extruder)));
    return colour.IsOk() ? colour : wxColour(120, 120, 120);
}

Json mcp_preview_render(Plater& plater, const Json& params) {
    const auto& result = mcp_preview_result(plater, params);
    const std::filesystem::path destination(text(params, "path"));
    require(destination.is_absolute() && destination.extension() == ".png" && std::filesystem::is_directory(destination.parent_path()),
            "preview_render needs an absolute .png path in an existing folder");
    const bool overwrite = flag(params, "overwrite");
    require(overwrite || !std::filesystem::exists(destination), "Destination exists; set overwrite=true explicitly");
    auto dimension = [&](const char* key) {
        if (!params.contains(key)) return 1024;
        const auto value = params[key].get<long long>();
        require(value >= 256 && value <= 2048, "Image dimensions must be 256 to 2048 pixels");
        return int(value);
    };
    const int width = dimension("width"), height = dimension("height");
    const std::string view = params.contains("view") ? text(params, "view") : "layer";
    require(view == "layer" || view == "top" || view == "front" || view == "iso", "view must be layer, top, front or iso");
    const std::string colour_by = params.contains("colorBy") ? text(params, "colorBy") : "role";
    require(colour_by == "role" || colour_by == "filament", "colorBy must be role or filament");
    const bool travel = flag(params, "includeTravel");

    std::vector<float> layers;
    for (const auto& move : result.moves)
        // Start/end G-code (purge line, z = 0) is not a print layer.
        if (move.type == EMoveType::Extrude && move.extrusion_role != erCustom && std::isfinite(move.print_z) && move.print_z > 1e-4f)
            layers.push_back(move.print_z);
    std::sort(layers.begin(), layers.end());
    layers.erase(std::unique(layers.begin(), layers.end(), [](float l, float r) { return std::abs(l - r) < 1e-4f; }), layers.end());
    require(!layers.empty(), "The slice result contains no extrusions");
    auto layer_at = [&](const char* key, std::size_t fallback) {
        if (!params.contains(key)) return fallback;
        const auto value = params[key].get<long long>();
        require(value >= 0 && std::size_t(value) < layers.size(), "Layer index is outside the sliced layers");
        return std::size_t(value);
    };
    const std::size_t layer = layer_at("layerIndex", view == "layer" ? 0 : layers.size() - 1);
    const float z_target = layers[layer];
    const float z_previous = layer > 0 ? layers[layer - 1] : -1.f;
    auto same = [](float l, float r) { return std::abs(l - r) < 1e-4f; };

    // Projection to the picture plane (u right, v up).
    auto project = [&](const Vec3f& p) -> Vec2d {
        if (view == "front") return {p.x(), p.z()};
        if (view == "iso") return {(p.x() - p.y()) * 0.70710678, p.z() * 0.81649658 + (p.x() + p.y()) * 0.40824829};
        return {p.x(), p.y()};
    };
    struct Segment { Vec2d a, b; float width; wxColour colour; bool faint; };
    std::vector<Segment> segments;
    std::map<std::string, wxColour> legend;
    BoundingBoxf bounds;
    const Vec3f* last = nullptr;
    for (std::size_t i = 0; i < result.moves.size(); ++i) {
        const auto& move = result.moves[i];
        const Vec3f* start = last;
        last = &move.position;
        if (!start || !move.position.allFinite() || !start->allFinite()) continue;
        const bool extrude = move.type == EMoveType::Extrude && move.extrusion_role != erCustom;
        if (!extrude && !(travel && view == "layer" && move.type == EMoveType::Travel)) continue;
        bool faint = false;
        if (view == "layer") {
            if (same(move.print_z, z_target)) faint = false;
            else if (extrude && z_previous >= 0 && same(move.print_z, z_previous)) faint = true;
            else continue;
        } else if (!extrude || move.print_z > z_target + 1e-4f) continue;
        wxColour colour;
        if (!extrude) colour = wxColour(60, 120, 255);
        else if (faint) colour = wxColour(215, 215, 215);
        else if (colour_by == "filament") {
            colour = mcp_filament_colour(move.extruder_id);
            legend["Filament " + std::to_string(int(move.extruder_id) + 1)] = colour;
        } else {
            colour = mcp_role_colour(move.extrusion_role);
            legend[ExtrusionEntity::role_to_string(move.extrusion_role)] = colour;
        }
        const float line = extrude && std::isfinite(move.width) && move.width > 0 ? move.width : 0.1f;
        Vec3f previous = *start;
        auto add = [&](const Vec3f& to) {
            const Vec2d a = project(previous), b = project(to);
            bounds.merge(a); bounds.merge(b);
            segments.push_back({a, b, line, colour, faint});
            previous = to;
        };
        // Only arc moves own their interpolation points; other moves can carry stale ones from the last arc.
        if (move.is_arc_move_with_interpolation_points())
            for (const auto& point : move.interpolation_points) if (point.allFinite()) add(point);
        add(move.position);
    }
    require(!segments.empty() && bounds.defined, "Nothing to draw for this selection");
    if (travel) legend["Travel"] = wxColour(60, 120, 255);

    const double margin = 24, header = 40;
    const Vec2d size = bounds.size().cwiseMax(Vec2d(1, 1));
    const double scale = (std::min)((width - 2 * margin) / size.x(), (height - 2 * margin - header) / size.y());
    auto to_pixel = [&](const Vec2d& p) {
        return wxPoint2DDouble(margin + (p.x() - bounds.min.x()) * scale + (width - 2 * margin - size.x() * scale) / 2,
                               height - margin - (p.y() - bounds.min.y()) * scale);
    };

    wxBitmap bitmap(width, height, 24);
    {
        wxMemoryDC dc(bitmap);
        dc.SetBackground(wxBrush(wxColour(246, 246, 246)));
        dc.Clear();
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
        require(gc != nullptr, "Native drawing context is unavailable");
        // Many segments: no antialiasing, so a whole plate stays within a few seconds.
        gc->SetAntialiasMode(segments.size() > 150000 ? wxANTIALIAS_NONE : wxANTIALIAS_DEFAULT);
        // Each connected run of same-coloured lines is drawn as one polyline (StrokeLines). Points closer than
        // 0.7 px to the previous kept point are dropped. Faint previous layer first, then toolpath order
        // (later layers cover earlier ones).
        std::vector<wxPoint2DDouble> run;
        wxColour run_colour;
        int run_pen = 0;
        wxPoint2DDouble tail;
        auto distance2 = [](const wxPoint2DDouble& l, const wxPoint2DDouble& r) {
            return (l.m_x - r.m_x) * (l.m_x - r.m_x) + (l.m_y - r.m_y) * (l.m_y - r.m_y);
        };
        auto flush = [&]() {
            if (!run.empty() && distance2(run.back(), tail) > 1e-6) run.push_back(tail);
            if (run.size() >= 2) {
                gc->SetPen(wxPen(run_colour, run_pen));
                gc->StrokeLines(run.size(), run.data());
            }
            run.clear();
        };
        for (int pass = 0; pass < 2; ++pass) {
            for (const auto& segment : segments) {
                if (segment.faint != (pass == 0)) continue;
                const int pen = (std::max)(1, int(std::lround(double(segment.width) * scale * (view == "layer" ? 0.9 : 0.6))));
                const auto a = to_pixel(segment.a), b = to_pixel(segment.b);
                const bool joins = !run.empty() && segment.colour == run_colour && pen == run_pen && distance2(tail, a) < 1.0;
                if (!joins) {
                    flush();
                    run_colour = segment.colour;
                    run_pen = pen;
                    run.push_back(a);
                }
                tail = b;
                if (distance2(run.back(), b) >= 0.49) run.push_back(b);
                if (run.size() >= 4000) { flush(); run.push_back(tail); }
            }
            flush();
        }
        gc.reset();
        dc.SetTextForeground(wxColour(30, 30, 30));
        dc.SetFont(wxFont(wxFontInfo(11)));
        std::ostringstream title;
        title.setf(std::ios::fixed);
        title.precision(2);
        if (view == "layer") title << "Layer " << layer + 1 << " / " << layers.size() << "   z = " << z_target << " mm";
        else title << view << " view, layers 1-" << layer + 1 << " of " << layers.size() << "   z <= " << z_target << " mm";
        dc.DrawText(wxString::FromUTF8(title.str()), 10, 8);
        int y = 34;
        dc.SetFont(wxFont(wxFontInfo(9)));
        for (const auto& [name, colour] : legend) {
            dc.SetBrush(wxBrush(colour));
            dc.SetPen(wxPen(wxColour(80, 80, 80)));
            dc.DrawRectangle(10, y + 2, 12, 12);
            dc.DrawText(wxString::FromUTF8(name), 28, y);
            y += 17;
        }
        dc.SelectObject(wxNullBitmap);
    }
    const auto directory = destination.parent_path() / (".bambu-mcp-image-" + boost::uuids::to_string(boost::uuids::random_generator()()));
    require(std::filesystem::create_directory(directory), "Cannot create owned image directory");
    struct Cleanup { std::filesystem::path directory; ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(directory, ignored); } } cleanup{directory};
    const auto source = directory / "preview.png";
    if (!bitmap.ConvertToImage().SaveFile(wxString::FromUTF8(source.string()), wxBITMAP_TYPE_PNG))
        mcp_fail("NATIVE_ERROR", "Native PNG encoder failed");
    const auto bytes = mcp_copy_gcode(source.string(), (directory / "publish.tmp").string(), destination.string(), overwrite, [] { return true; });
    Json roles = Json::array();
    for (const auto& [name, colour] : legend) roles.push_back({{"name", name}, {"colour", colour.GetAsString(wxC2S_HTML_SYNTAX).ToStdString()}});
    return {{"path", destination.string()}, {"mimeType", "image/png"}, {"bytes", bytes}, {"width", width}, {"height", height},
        {"view", view}, {"colorBy", colour_by}, {"layerIndex", layer}, {"layerZ", z_target}, {"layerCount", layers.size()},
        {"segmentCount", segments.size()}, {"legend", roles}, {"sliceResultId", slice_result.id}};
}

// ---------------------------------------------------------------------------------------------------------------
// Project backups
// ---------------------------------------------------------------------------------------------------------------

std::chrono::steady_clock::time_point mcp_last_backup{};

std::string mcp_write_project_backup(Plater& plater) {
    require(!plater.model().objects.empty(), "The project is empty; nothing to back up");
    const boost::filesystem::path dir = boost::filesystem::path(data_dir()) / "mcp_backups" / "projects";
    boost::filesystem::create_directories(dir);
    std::string name = into_u8(plater.get_project_name());
    for (auto& ch : name) if (std::string("<>:\"/\\|?*").find(ch) != std::string::npos || static_cast<unsigned char>(ch) < 32) ch = '_';
    if (name.empty()) name = "Projekt";
    const auto stamp = boost::posix_time::to_iso_string(boost::posix_time::second_clock::local_time());
    const auto path = dir / (stamp + "_" + boost::uuids::to_string(boost::uuids::random_generator()()) + "_" + name + ".3mf");
    // Silence: the open project keeps its own file name and its unsaved state.
    if (plater.export_3mf(path, SaveStrategy::Silence) != 0 || !boost::filesystem::is_regular_file(path))
        mcp_fail("NATIVE_ERROR", "Native project export for the backup failed");
    // Keep the newest 30 backups.
    std::vector<boost::filesystem::path> files;
    for (const auto& entry : boost::filesystem::directory_iterator(dir))
        if (entry.path().extension() == ".3mf") files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    for (std::size_t i = 0; files.size() > 30 && i < files.size() - 30; ++i) {
        boost::system::error_code ignored;
        boost::filesystem::remove(files[i], ignored);
    }
    mcp_last_backup = std::chrono::steady_clock::now();
    return path.string();
}

Json mcp_project_backup(Plater& plater, const Json&) {
    return {{"path", mcp_write_project_backup(plater)}, {"folder", (boost::filesystem::path(data_dir()) / "mcp_backups" / "projects").string()},
        {"kept", 30}};
}

// Called after every successful changing tool; writes at most one backup every three minutes.
std::string mcp_auto_backup(Plater& plater, const std::string& method) {
    static const std::set<std::string> skip = {"project.save", "project.backup", "project.new", "project.open",
        "export.gcode", "export.sliced_3mf", "export.geometry", "view.capture", "preview.render", "view.set",
        "slice.start", "slice.start_batch", "job.cancel", "object.select", "selection.all", "selection.clear",
        "plate.select", "preferences.set", "device.select", "device.connect.import"};
    if (skip.count(method) || boost::algorithm::starts_with(method, "device.") || boost::algorithm::starts_with(method, "account.") ||
        boost::algorithm::starts_with(method, "calibration.") || plater.model().objects.empty())
        return {};
    if (mcp_last_backup != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() - mcp_last_backup < std::chrono::minutes(3))
        return {};
    try {
        return mcp_write_project_backup(plater);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "MCP automatic project backup failed: " << e.what();
        mcp_last_backup = std::chrono::steady_clock::now();
        return {};
    }
}

void register_control_handlers(std::map<std::string, Handler>& handlers) {
    handlers.emplace("process.settings.get", mcp_process_settings_get);
    handlers.emplace("process.settings.update", mcp_process_settings_update);
    handlers.emplace("filament.settings.get", mcp_filament_settings_get);
    handlers.emplace("filament.settings.update", mcp_filament_settings_update);
    handlers.emplace("filament.slots.get", mcp_filament_slots_get);
    handlers.emplace("filament.slot.add", mcp_filament_slot_add);
    handlers.emplace("filament.slot.delete", mcp_filament_slot_delete);
    handlers.emplace("filament.slot.update", mcp_filament_slot_update);
    handlers.emplace("filament.map.set", mcp_filament_map_set);
    handlers.emplace("support.paint_region", mcp_support_paint_region);
    handlers.emplace("preview.render", mcp_preview_render);
    handlers.emplace("project.backup", mcp_project_backup);
}
