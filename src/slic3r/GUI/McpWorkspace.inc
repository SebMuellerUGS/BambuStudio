// Included inside McpTools.cpp. The worker receives only immutable geometry.
using WorkClock=std::chrono::steady_clock;
const std::vector<std::pair<std::string,std::string>> work_goals={
    {"auto","Automatische Optimierung"},{"strength","Maximale Stabilität"},
    {"surface","Maximale Oberflächenqualität"},{"time","Minimale Druckzeit"},
    {"material","Minimaler Materialverbrauch"},{"accuracy","Maximale Maßhaltigkeit"}};
// Process keys the advisor reads, proposes and restores. Brim and bridge keys added for adhesion and bridge rules.
const std::vector<std::string> work_keys={"wall_loops","layer_height","top_shell_layers","precise_outer_wall","sparse_infill_density",
    "brim_type","brim_width","bridge_flow","bridge_speed"};
struct WorkPart {
    std::shared_ptr<const TriangleMesh> mesh;
    Transform3d transform;
    double bed;
    size_t group=0;   // object instance on the plate, for the adhesion rule
};
struct WorkProgress { std::atomic<bool> pause{false}; std::atomic<int> percent{0}; };
struct WorkAreas {
    double area=0, bed=0, steep=0;
    size_t blocks=0,hits=0;
    bool paused=false,saved=false;
    std::vector<double> group_bed;   // bed contact per object instance
};
WorkAreas measure_parts(const std::vector<WorkPart>& parts,std::shared_ptr<WorkProgress> progress,std::filesystem::path dir,size_t groups) {
    WorkAreas sum;
    sum.group_bed.assign(groups,0.);
    std::error_code ec;
    std::filesystem::create_directories(dir,ec);
    auto history=dir/"areas-v1.tsv";
    std::map<std::string,WorkAreas> cache;
    if(std::filesystem::is_regular_file(history,ec) && std::filesystem::file_size(history,ec)<16000000) {
        std::ifstream in(history);
        in.imbue(std::locale::classic());
        WorkAreas a; std::string key;
        while(in>>key>>a.area>>a.bed>>a.steep)
            if(key.size()==40 && std::isfinite(a.area) && a.area>=0 && a.bed>=0 && a.steep>=0 &&
                a.bed+a.steep<=a.area*1.000001) cache[key]=a;
    }
    if(cache.size()>75000) cache.clear();
    size_t total=0,done=0;
    for(const auto& part:parts) total+=part.mesh->its.indices.size();
    auto save=[&] {
        auto temp=dir/(boost::uuids::to_string(boost::uuids::random_generator()())+".tmp");
        std::ofstream out(temp);
        out.imbue(std::locale::classic());
        out<<std::setprecision(17);
        for(const auto& row:cache)
            out<<row.first<<' '<<row.second.area<<' '<<row.second.bed<<' '<<row.second.steep<<'\n';
        out.close();
        if(out) std::filesystem::rename(temp,history,ec);
        sum.saved=bool(out) && !ec;
        if(!sum.saved) std::filesystem::remove(temp,ec);
    };
    auto checkpoint=WorkClock::now();
    for(const auto& part:parts) {
        const auto& mesh=part.mesh->its;
        const double sign=part.transform.linear().determinant()<0?-1.:1.;
        for(size_t start=0;start<mesh.indices.size();start+=32768) {
            if(progress->pause.load()){sum.paused=true;save();return sum;}
            const auto end=(std::min)(start+32768,mesh.indices.size());
            boost::uuids::detail::sha1 digest;
            digest.process_bytes(part.transform.matrix().data(),16*sizeof(double));
            digest.process_bytes(&part.bed,sizeof(double));
            for(size_t f=start;f<end;++f)
                for(int j=0;j<3;++j)
                    digest.process_bytes(mesh.vertices.at(size_t(mesh.indices[f][j])).data(),3*sizeof(float));
            boost::uuids::detail::sha1::digest_type hash;
            digest.get_digest(hash);
            std::ostringstream hex;
            hex<<std::hex<<std::setfill('0');
            for(size_t i=0;i<sizeof(hash);++i) hex<<std::setw(2)<<unsigned(reinterpret_cast<unsigned char*>(&hash)[i]);
            auto key=hex.str();
            auto hit=cache.find(key);
            WorkAreas a;
            if(hit!=cache.end()){a=hit->second;++sum.hits;}
            else {
                for(size_t f=start;f<end;++f) {
                    const auto& ids=mesh.indices[f];
                    const Vec3d x=part.transform*mesh.vertices[ids[0]].cast<double>();
                    const Vec3d y=part.transform*mesh.vertices[ids[1]].cast<double>();
                    const Vec3d z=part.transform*mesh.vertices[ids[2]].cast<double>();
                    const Vec3d n=(y-x).cross(z-x);
                    double len=n.norm();
                    if(len<=1e-12) continue;
                    a.area+=len/2;
                    if((std::max)({std::abs(x.z()-part.bed),std::abs(y.z()-part.bed),std::abs(z.z()-part.bed)})<=.05) a.bed+=len/2;
                    else if(sign*n.z()/len<=-.7071067811865475) a.steep+=len/2;
                }
                if(cache.size()<100000) cache.emplace(key,a);
            }
            sum.area+=a.area;sum.bed+=a.bed;sum.steep+=a.steep;
            if(part.group<sum.group_bed.size()) sum.group_bed[part.group]+=a.bed;
            ++sum.blocks; done+=end-start; progress->percent=int(100*done/total);
            if(WorkClock::now()-checkpoint>std::chrono::seconds(3)){save();checkpoint=WorkClock::now();}
        }
    }
    save();
    return sum;
}
std::string work_uuid(){return boost::uuids::to_string(boost::uuids::random_generator()());}
wxString work_label(const std::string& s){return wxString::FromUTF8(s.c_str());}
Json execute(Plater&,const std::string&,const Json&);
struct Workspace;
Workspace* workspace=nullptr;
struct Workspace : wxScrolledWindow {
    Plater& p;
    int source_plate=-1;
    std::string file_stamp(const std::string& file) const {
        if(file.empty()) return {};
        const auto path=std::filesystem::u8path(file);
        std::error_code ec;
        if(!std::filesystem::is_regular_file(std::filesystem::symlink_status(path,ec)) || ec) return {};
        const auto size=std::filesystem::file_size(path,ec);
        if(ec || !size) return {};
        const auto time=std::filesystem::last_write_time(path,ec);
        if(ec) return {};
        return std::to_string(size)+":"+std::to_string(time.time_since_epoch().count())+":"+mcp_gcode_identity(file);
    }
    wxButton *compare_btn,*restore_btn;
    Json history=Json::array(),comparison=Json::object();
    std::string phase,child,checkpoint,checkpoint_file,checkpoint_stamp,history_guard;
    std::filesystem::path journal() const { return std::filesystem::u8path(data_dir())/"mcp_advisor"/"workspace-v2.json"; }
    void persist();
    void restore();
    void compare_step();
    void start_trial();
    void undo_last();
    bool can_undo() const {return !history.empty() && phase.empty() && !worker.valid();}
    wxTimer timer;
    wxChoice* goals;
    wxButton *start_btn,*pause_btn,*apply_btn,*undo_btn;
    wxTextCtrl* details;
    wxGauge* gauge;
    std::shared_ptr<WorkProgress> progress;
    std::future<WorkAreas> worker;
    WorkAreas areas;
    Json edits=Json::array(),events=Json::array();
    std::string id,state="idle",goal="auto",fingerprint,preset,copy,backup,error;
    std::map<std::string,std::string> before;
    double nozzle=0,low=0,high=0;
    uint64_t seq=0;
    int reported_percent=-1;
    struct WorkGroup {std::string name; double height=0;};
    std::vector<WorkGroup> groups;
    bool warp_prone=false;
    std::string place_working_copy() const;
    void prune_checkpoints(const boost::filesystem::path& directory) const;
    bool locked=false;
    struct Pending {WorkClock::time_point until; std::function<void(Json)> complete;};
    std::vector<Pending> waiting;
    std::deque<std::pair<std::string,Json>> snapshots;
    Workspace(wxWindow*,Plater&);
    ~Workspace() override {
        timer.Stop();
        if(workspace==this) workspace=nullptr;
        if(progress) progress->pause=true;
        if(worker.valid()) worker.wait();
    }
    void render();
    void tick();
    std::string identity() {
        return plate_fingerprint(p)+"/"+std::to_string(p.get_partplate_list().get_curr_plate_index())+
            "/"+into_u8(p.get_project_filename())+"/"+slice_fingerprint(p);
    }
    Json changes(uint64_t after) const {
        Json list=Json::array();
        for(const auto& x:events) if(x.at("seq").get<uint64_t>()>after) list.push_back(x);
        return {{"cursor",seq},{"events",list},{"reset",after>seq || (!events.empty() && after<events.front().at("seq").get<uint64_t>()-1)}};
    }
    void deliver(bool all) {
        for(auto it=waiting.begin();it!=waiting.end();) {
            if(!all && it->until>WorkClock::now()){++it;continue;}
            auto data=changes(all?seq-1:seq);
            it->complete({{"content",Json::array({{{"type","text"},{"text",data.dump()}}})},{"structuredContent",data}});
            it=waiting.erase(it);
        }
    }
    void emit(const std::string& kind,Json data=Json::object()) {
        events.push_back({{"seq",++seq},{"kind",kind},{"data",data}});
        if(events.size()>96) events.erase(events.begin());
        deliver(true);
    }
    Json describe() const {
        return {{"comparison",comparison},{"phase",phase},{"sliceJobId",child},{"checkpoint",checkpoint},
            {"restorePlate",source_plate},{"restoreProject",checkpoint_file},{"undoDepth",history.size()},
            {"undoId",history.empty()?Json(nullptr):history.back().at("id")},{"id",id},{"state",state},{"goal",goal},{"changes",edits},{"cursor",seq},{"progress",progress?progress->percent.load():0},
            {"areasMm2",{{"surface",areas.area},{"contact",areas.bed},{"steep",areas.steep}}},
            {"blocks",areas.blocks},{"cacheHits",areas.hits},{"checkpointSaved",areas.saved},{"error",error},
            {"workingCopy",copy},{"backup",backup},{"scope","selected plate analysis; global process settings"}};
    }
    void read_limits(const DynamicPrintConfig& full){
        nozzle=0;
        if(auto* diam=full.option<ConfigOptionFloats>("nozzle_diameter"))
            for(double d:diam->values) if(d>0 && (!nozzle || d<nozzle)) nozzle=d;
        low=nozzle*.25;high=nozzle*.70;
        if(auto* mins=full.option<ConfigOptionFloats>("min_layer_height"))
            for(double d:mins->values) if(d>0) low=(std::max)(low,d);
        if(auto* maxs=full.option<ConfigOptionFloats>("max_layer_height"))
            for(double d:maxs->values) if(d>0) high=(std::min)(high,d);
    }
    void start(std::string choice,bool continuing=false) {
        require(!worker.valid() && p.printer_technology()==ptFFF && !p.only_gcode_mode() && !p.is_gcode_3mf(),"Editable idle FFF project required");
        auto& plates=p.get_partplate_list();
        int pi=plates.get_curr_plate_index();
        auto* plate=plates.get_plate(pi);
        require(plate && !plate->is_locked(),"Select an unlocked plate");
        std::vector<WorkPart> parts;
        std::vector<WorkGroup> found;
        for(size_t oi=0;oi<p.model().objects.size();++oi){
            const auto* obj=p.model().objects[oi];
            for(size_t ii=0;ii<obj->instances.size();++ii){
                const auto* instance=obj->instances[ii];
                if(!obj->printable || !instance->printable || plates.find_instance(int(oi),int(ii))!=pi) continue;
                const size_t group=found.size();
                found.push_back({obj->name,obj->instance_bounding_box(ii).size().z()});
                for(const auto* v:obj->volumes) if(v->is_model_part() && v->mesh_ptr() && v->mesh().facets_count())
                    parts.push_back({v->get_mesh_shared_ptr(),instance->get_matrix()*v->get_matrix(),plate->get_bounding_box().min.z(),group});
            }
        }
        require(!parts.empty(),"Keine druckbare Geometrie auf der Platte.");
        auto& config=*mcp_control_tab(Preset::TYPE_PRINT).get_config();
        auto full=wxGetApp().preset_bundle->full_config_secure();
        require(!full.has("spiral_mode") || full.opt_serialize("spiral_mode")!="1","Spiralmodus wird nicht unterstützt.");
        if(!continuing) {
            if(history_guard!=identity()) history=Json::array();
            comparison=Json::object();
        }
        if(!continuing && (checkpoint_file.empty() || fingerprint!=identity() || checkpoint_stamp.empty() ||
                file_stamp(checkpoint_file)!=checkpoint_stamp)) {
            auto next_checkpoint=work_uuid();
            const auto directory=boost::filesystem::path(data_dir())/"mcp_workspace";
            boost::filesystem::create_directories(directory);
            auto file=directory/("Start-"+next_checkpoint+".3mf");
            require(!boost::filesystem::exists(file) && p.export_3mf(file,SaveStrategy::Silence)==0,
                    "Projektstand konnte nicht gesichert werden.");
            checkpoint=next_checkpoint;
            checkpoint_file=file.string();
            checkpoint_stamp=file_stamp(checkpoint_file);
            prune_checkpoints(directory);
        }
        auto mark=identity();
        std::map<std::string,std::string> values;
        for(const auto& key:work_keys)
            if(config.has(key)) values[key]=config.opt_serialize(key);
        read_limits(full);
        warp_prone=false;
        if(auto* types=full.option<ConfigOptionStrings>("filament_type"))
            for(const auto& type:types->values)
                for(const char* prone:{"ASA","ABS","PC","PA","PA-CF","PA6","PAHT","PET-CF"})
                    if(boost::algorithm::istarts_with(type,prone)) warp_prone=true;
        auto task=std::make_shared<WorkProgress>();
        const size_t group_count=found.size();
        worker=std::async(std::launch::async,measure_parts,std::move(parts),task,std::filesystem::u8path(data_dir())/"mcp_advisor",group_count);
        groups=std::move(found);reported_percent=-1;
        source_plate=pi;progress=task;goal=choice;state="running";id=work_uuid();before=std::move(values);
        fingerprint=std::move(mark);preset=wxGetApp().preset_bundle->prints.get_edited_preset().name;
        areas={};edits=Json::array();copy.clear();backup.clear();error.clear();
        for(size_t i=0;i<work_goals.size();++i) if(goal==work_goals[i].first) goals->SetSelection(int(i));
        wxGetApp().app_config->set("mcp_advisor_goal",goal);
        persist();
        emit("analysis.started",{{"id",id},{"goal",goal}});
        timer.Start(125);
    }

    void propose(const Json* custom=nullptr) {
        auto candidate=wxGetApp().preset_bundle->full_config_secure();
        Json next=Json::array();
        std::set<std::string> keys;
        auto store=[&](const std::string& k,const std::string& value,const std::string& why){
            candidate.set_deserialize_strict(k,value);
            auto changed=candidate.opt_serialize(k);
            if(changed!=before.at(k)) next.push_back({{"key",k},{"before",before.at(k)},{"after",changed},{"reason",why}});
        };
        auto put=[&](std::string k,double x,std::string why){
            require(before.count(k) && keys.insert(k).second && !why.empty(),"Unknown or repeated key");
            bool ok=k=="layer_height"?nozzle>0 && x>=low && x<=high:
                k=="sparse_infill_density"?x>=0 && x<=100:k=="precise_outer_wall"?x==0 || x==1:
                k=="brim_width"?x>=0 && x<=20:k=="bridge_flow"?x>=0.5 && x<=2:k=="bridge_speed"?x>=1 && x<=100:
                x==std::floor(x) && x>=1 && x<=20;
            require(ok && std::isfinite(x),"Value outside advisor range");
            std::ostringstream out; out.imbue(std::locale::classic());out<<x;
            if(k=="sparse_infill_density") out<<'%';
            // Per-extruder lists (e.g. bridge_speed "50,50,50") keep their length.
            std::string value=out.str(),list=value;
            for(size_t n=std::count(before.at(k).begin(),before.at(k).end(),',');n>0;--n) list+=","+value;
            store(k,list,why);
        };
        auto put_text=[&](const std::string& k,const std::string& value,const std::string& why){
            require(before.count(k) && keys.insert(k).second && !why.empty(),"Unknown or repeated key");
            store(k,value,why);
        };
        if(custom) {
            for(const auto& item:*custom) put(text(item,"key"),item.at("value").get<double>(),text(item,"reason"));
            require(!next.empty(),"No effective changes");
        } else {
            auto read=[&](const std::string& k){
                if(!before.count(k)) return -1.;
                std::istringstream s(before.at(k));s.imbue(std::locale::classic());
                double x=0; if(!(s>>x)) return -1.;
                if(s.peek()=='%') s.get();
                // Per-extruder lists: the first entry counts.
                return s.peek()==std::char_traits<char>::eof() || s.peek()==','?x:-1.;
            };
            const double wall=read("wall_loops"),fill=read("sparse_infill_density"),layer=read("layer_height"),top=read("top_shell_layers");
            const bool steep=areas.steep>areas.area*.12;
            auto height=[&](double ratio,bool fine){
                if(nozzle<=0 || layer<=0 || low>high) return;
                double target=std::clamp(std::round(nozzle*ratio*100.)/100.,low,high);
                if(fine?target<layer:target>layer)
                    put("layer_height",target,fine?"Feinere Schichten reduzieren sichtbare Stufen.":"Weniger Lagen sparen Zeit. Details prüfen.");
            };
            if(goal=="strength") {
                if(wall>0 && wall<4) put("wall_loops",4,"Mehr Wandlinien verstärken die Hülle.");
                if(fill>0 && fill<30) put("sparse_infill_density",30,"Dichteres Infill stützt die Hülle. Gewicht und Zeit steigen.");
            } else if(goal=="surface") {
                height(.30,true);
                if(top>0 && top<5) put("top_shell_layers",5,"Mehr Decklagen reduzieren sichtbares Infill.");
            } else if(goal=="time" || goal=="material") {
                if(goal=="time") height(steep?.55:.65,false);
                const int target=goal=="time"?15:10;
                if(fill>target && fill<100) put("sparse_infill_density",target,"Weniger Infill spart Material und Zeit. Festigkeit prüfen.");
            } else {
                if(goal=="accuracy") height(.35,true);
                else {
                    if(steep) height(.4,true);
                    else if(areas.bed>0) height(.45,false);
                    if(wall>0 && wall<3) put("wall_loops",3,"Drei Wandlinien als Kompromiss für die Hülle.");
                    if(top>0 && top<4) put("top_shell_layers",4,"Deckflächen besser schließen.");
                }
                if(read("precise_outer_wall")==0) put("precise_outer_wall",1,"Präzise Außenkontur aktivieren. Passungen am Probedruck messen.");
            }
            // Adhesion: a small bed contact compared with the height lets the first layer lift (corners, ASA/ABS warping).
            if(before.count("brim_type") && before.count("brim_width")) {
                const double contact_limit=warp_prone?400.:150.,ratio_limit=warp_prone?1.0:1.5;
                double worst=0;size_t worst_group=0;
                for(size_t g=0;g<groups.size() && g<areas.group_bed.size();++g){
                    const double height=groups[g].height,contact=areas.group_bed[g];
                    if(height<=0) continue;
                    const double ratio=height/std::sqrt((std::max)(contact,1.));
                    const double risk=(contact<contact_limit?1.:0.)+ratio/ratio_limit;
                    if(risk>=1. && risk>worst){worst=risk;worst_group=g;}
                }
                if(worst>0){
                    const double width=warp_prone?8.:5.;
                    std::ostringstream why;why.imbue(std::locale::classic());
                    why<<std::fixed<<std::setprecision(0)<<"Kleine Auflage bei \""<<groups[worst_group].name<<"\" ("
                       <<areas.group_bed[worst_group]<<" mm² auf "<<groups[worst_group].height<<" mm Höhe)"
                       <<(warp_prone?". ASA/ABS verzieht sich leicht":"")<<". Ein Rand hält die erste Schicht am Bett.";
                    const auto type=before.at("brim_type");
                    if(type!="outer_only" && type!="outer_and_inner") put_text("brim_type","outer_only",why.str());
                    if(read("brim_width")<width) put("brim_width",width,"Randbreite für sichere Haftung"+std::string(warp_prone?" bei ASA/ABS.":"."));
                }
            }
            // Bridges and overhangs: Seb's values 1.6 / 10 mm/s for denser, slower bridge lines and smoother undersides.
            if(goal!="time" && goal!="material" && areas.area>0 && (areas.steep>areas.area*.03 || areas.steep>100.)){
                std::ostringstream why;why.imbue(std::locale::classic());
                why<<std::fixed<<std::setprecision(0)<<"Brücken und Überhänge erkannt ("<<areas.steep<<" mm²). ";
                if(before.count("bridge_flow") && read("bridge_flow")>=0 && read("bridge_flow")<1.6)
                    put("bridge_flow",1.6,why.str()+"Mehr Material pro Brückenlinie schließt Lücken an der Unterseite.");
                if(before.count("bridge_speed") && read("bridge_speed")>10)
                    put("bridge_speed",10,why.str()+"Langsame Brücken hängen weniger durch.");
            }
        }
        require(candidate.validate().empty(),"Ungültige Profilkombination.");
        edits=std::move(next);
    }

    void commit(bool reverse){
        require(state==(reverse?"applied":"ready") && !edits.empty() && identity()==fingerprint,
            "Projekt oder Vorschau geändert. Neu analysieren.");
        auto& tab=mcp_control_tab(Preset::TYPE_PRINT);
        const DynamicPrintConfig previous(*tab.get_config());
        const auto filename=p.get_project_filename(".3mf");
        Json values=Json::object();
        for(const auto& e:edits){
            const auto key=text(e,"key");
            require(previous.opt_serialize(key)==text(e,reverse?"after":"before"),"Wert geändert");
            values[key]=e.at(reverse?"before":"after");
        }
        if(!reverse){
            backup=mcp_write_project_backup(p);
            copy=place_working_copy();
        }
        try {
            mcp_process_settings_update(p,{{"expectedPreset",preset},{"values",values}});
            for(auto it=values.begin();it!=values.end();++it)
                require(tab.get_config()->opt_serialize(it.key())==it.value().get<std::string>(),"Profil hat abweichenden Wert übernommen.");
            if(!reverse){
                const boost::filesystem::path work(copy);
                if(p.export_3mf(work,SaveStrategy::Silence)!=0 || !boost::filesystem::is_regular_file(work) ||
                   !boost::filesystem::file_size(work)) throw RpcError("NATIVE_ERROR","Arbeitskopie konnte nicht gespeichert werden.");
                p.set_project_filename(work_label(copy));
            }
            fingerprint=identity();
        } catch(...) {
            state="failed";error="Änderung fehlgeschlagen. Sicherung prüfen: "+backup;
            tab.load_config(previous);
            p.on_config_change(wxGetApp().preset_bundle->full_config_secure());
            p.update_project_dirty_from_presets();
            if(p.get_project_filename(".3mf")!=filename) p.set_project_filename(filename);
            if(!reverse){boost::system::error_code ec;boost::filesystem::remove(boost::filesystem::path(copy),ec);copy.clear();}
            render();
            throw;
        }
        state=reverse?"undone":"applied";
        if(!reverse) {
            if(history.size()>=20) history.erase(history.begin());
            history.push_back({{"id",id},{"edits",edits},{"preset",preset},{"copy",copy},{"backup",backup},{"goal",goal}});
            checkpoint_file=copy;
            checkpoint_stamp=file_stamp(copy);
        }
        history_guard=fingerprint;
        emit(reverse?"transaction.undone":"transaction.applied",{{"id",id},{"values",values}});
    }
    Json control(const Json& a){
        auto action=text(a,"action");
        if(action=="status") return describe();
        require(!locked,"Workspace busy");
        struct Guard{bool& flag;~Guard(){flag=false;}} guard{locked};
        locked=true;
        require(phase.empty(),"Vergleich läuft. Bitte Abschluss abwarten.");
        if(action=="restore") restore();
        else if(action=="undo"){
            require(can_undo() && text(a,"id")==text(history.back(),"id") && text(a,"confirm")=="UNDO_SETTINGS","Aktuelle Rückgängig-ID und Bestätigung erforderlich.");
            undo_last();
        }
        else if(action=="start") start(text(a,"goal"));
        else if(action=="resume"){
            require(state=="paused","Keine pausierte Analyse.");
            if(state=="paused") require(identity()==fingerprint,"Projekt geändert.");

            start(goal,true);
        } else {
            require(!id.empty() && text(a,"id")==id,"Veraltete Analyse-ID.");
            if(action=="pause"){require(worker.valid(),"Keine laufende Analyse");progress->pause=true;}
            else if(action=="compare"){
                require(text(a,"confirm")=="COMPARE_COPY" && state=="ready" && !edits.empty() && fingerprint==identity(),"Vorschau und Bestätigung erforderlich.");
                comparison=Json::object();
                phase="baseline";
                try { start_trial(); } catch(...) {phase.clear();child.clear();throw;}
            }
            else if(action=="refine"){
                require(state=="ready" && identity()==fingerprint && a.contains("edits"),"Aktuelle Vorschau erforderlich.");
                comparison=Json::object();propose(&a.at("edits"));id=work_uuid();emit("analysis.refined",{{"id",id}});
            } else {
                require(action=="apply","Invalid action");
                require(text(a,"confirm")=="APPLY_SETTINGS","Confirmation required");
                commit(false);
            }
        }
        persist();render();return describe();
    }
};
void Workspace::tick(){
    if(locked) return;
    if(!phase.empty() && !p.is_loading_project() && !modal_open()) {
        locked=true;
        try {compare_step();}
        catch(const std::exception& e) {
            error=e.what(); comparison["error"]=error;
            phase.clear();child.clear();persist();render();emit("comparison.failed",{{"id",id}});
        }
        locked=false;
    }
    if(worker.valid() && !p.is_loading_project()){
        int percent=progress->percent.load();
        if(worker.wait_for(std::chrono::seconds(0))==std::future_status::ready){
            try {
                areas=worker.get();
                if(areas.paused) state="paused";
                else if(identity()!=fingerprint) state="stale";
                else {
                    require(areas.area>0 && std::isfinite(areas.area),"Ungültige Oberfläche.");
                    propose();state="ready";
                }
            } catch(const std::exception& e){state="failed";error=e.what();}
            persist();render();emit("analysis."+state,{{"id",id}});
        } else if(gauge->GetValue()!=percent){
            gauge->SetValue(percent);
            // Report in 10 % steps so the 96-event buffer is not flooded during long analyses.
            if(percent/10!=reported_percent/10){reported_percent=percent;emit("analysis.progress",{{"id",id},{"percent",percent}});}
        }
    }
    deliver(false);
    if(!worker.valid() && phase.empty() && waiting.empty()) timer.Stop();
}

Json workspace_call(Plater& p,const std::string& name,const Json& a){
    if(!workspace || &workspace->p!=&p) throw RpcError("UNAVAILABLE","Workspace unavailable");
    auto& w=*workspace;
    if(name=="control") return w.control(a);
    if(name=="events") return w.changes(a.at("after").get<uint64_t>());
    if(name=="batch"){
        Json results=Json::array();
        for(const auto& call:a.at("calls")){
            const auto tool=text(call,"name");
            const auto args=call.value("args",Json::object());
            require(tool!="workspace_events" || !args.contains("waitMs"),"No waiting in batches");
            auto r=McpTools::call(p,tool,args);
            results.push_back({{"name",tool},{"data",r.at("structuredContent")},{"isError",r.value("isError",false)}});
        }
        return {{"results",results}};
    }
    if(p.is_loading_project()) throw RpcError("BUSY","Loading project");
    Json now={{"app",app_state(p)},{"model",model_state(p)},{"workspace",w.describe()},
        {"process",mcp_process_settings_get(p,{{"keys",work_keys}}).at("values")}};
    auto base=a.value("base",std::string{});
    auto& cache=w.snapshots;
    auto it=std::find_if(cache.begin(),cache.end(),[&](const auto& x){return x.first==base;});
    if(it!=cache.end() && it->second==now) return {{"revision",base},{"patch",Json::array()}};
    auto rev=work_uuid();
    Json reply={{"revision",rev}};
    if(it==cache.end()) reply["full"]=now;
    else reply["patch"]=Json::diff(it->second,now);
    if(now.dump().size()<=1048576){cache.emplace_back(rev,std::move(now));if(cache.size()>8) cache.pop_front();}
    return reply;
}

Workspace::Workspace(wxWindow* parent,Plater& plater):
    wxScrolledWindow(parent,wxID_ANY,wxDefaultPosition,wxDefaultSize,wxVSCROLL),p(plater),timer(this){
    SetMinSize(wxSize(FromDIP(314),-1));SetScrollRate(0,FromDIP(12));
    auto* layout=new wxBoxSizer(wxVERTICAL);
    int gap=FromDIP(9);
    auto* title=new wxStaticText(this,wxID_ANY,work_label("KI · Druckassistent"));
    title->SetFont(title->GetFont().Bold().Larger());
    layout->Add(title,0,wxALL,gap);
    goals=new wxChoice(this,wxID_ANY);
    auto saved=wxGetApp().app_config->get("mcp_advisor_goal");
    for(const auto& item:work_goals){
        goals->Append(work_label(item.second));
        if(item.first==saved) goal=saved;
    }
    for(size_t i=0;i<work_goals.size();++i) if(goal==work_goals[i].first) goals->SetSelection(int(i));
    layout->Add(goals,0,wxEXPAND|wxLEFT|wxRIGHT,gap);
    auto* row=new wxBoxSizer(wxHORIZONTAL);
    start_btn=new wxButton(this,wxID_ANY,"Analysieren");
    pause_btn=new wxButton(this,wxID_ANY,"Pause");
    row->Add(start_btn,1,wxRIGHT,gap);row->Add(pause_btn,1);
    layout->Add(row,0,wxALL|wxEXPAND,gap);
    gauge=new wxGauge(this,wxID_ANY,100,wxDefaultPosition,wxSize(-1,FromDIP(7)));
    layout->Add(gauge,0,wxEXPAND|wxLEFT|wxRIGHT,gap);
    details=new wxTextCtrl(this,wxID_ANY,"",wxDefaultPosition,wxSize(-1,FromDIP(215)),wxTE_MULTILINE|wxTE_READONLY|wxTE_WORDWRAP);
    layout->Add(details,1,wxALL|wxEXPAND,gap);
    apply_btn=new wxButton(this,wxID_ANY,work_label("In Arbeitskopie übernehmen"));
    compare_btn=new wxButton(this,wxID_ANY,work_label("A/B slicen · Arbeitskopie aktivieren"));
    restore_btn=new wxButton(this,wxID_ANY,work_label("Letzten Auftrag laden"));
    layout->Add(compare_btn,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    undo_btn=new wxButton(this,wxID_ANY,work_label("Änderungen rückgängig"));
    layout->Add(apply_btn,0,wxEXPAND|wxLEFT|wxRIGHT,gap);
    layout->Add(undo_btn,0,wxALL|wxEXPAND,gap);
    layout->Add(restore_btn,0,wxEXPAND|wxLEFT|wxRIGHT|wxBOTTOM,gap);
    SetSizer(layout);
    auto invoke=[this](std::string action){
        try{
            execute(p,"workspace.control",{{"action",action},{"goal",work_goals.at(size_t(goals->GetSelection())).first},
                {"id",action=="undo" && !history.empty()?text(history.back(),"id"):id},
                {"confirm",action=="compare"?"COMPARE_COPY":action=="apply"?"APPLY_SETTINGS":"UNDO_SETTINGS"}});
        }catch(const std::exception& e){render();wxMessageBox(work_label(e.what()),"KI",wxOK|wxICON_WARNING,this);}
    };
    compare_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("compare");});
    restore_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("restore");});
    start_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("start");});
    pause_btn->Bind(wxEVT_BUTTON,[this,invoke](wxCommandEvent&){invoke(state=="running"?"pause":"resume");});
    apply_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("apply");});
    undo_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("undo");});
    goals->Bind(wxEVT_CHOICE,[this](wxCommandEvent&){render();});
    Bind(wxEVT_TIMER,[this](wxTimerEvent&){tick();},timer.GetId());
    try {
        if(std::filesystem::is_regular_file(journal()) && std::filesystem::file_size(journal())<4194304) {
            std::ifstream input(journal(),std::ios::binary);
            Json info;input>>info;
            checkpoint_file=text(info,"restoreProject");source_plate=info.at("plate").get<int>();
        }
    } catch(...) {error="Letzter Auftrag nicht lesbar.";}
    render();workspace=this;
}

void Workspace::render(){
    bool running=worker.valid(),same=work_goals.at(size_t(goals->GetSelection())).first==goal;
    const bool free=!running && phase.empty();
    goals->Enable(free);start_btn->Enable(free);
    pause_btn->SetLabel(running?"Pause":"Fortsetzen");
    pause_btn->Enable(running || (free && same && state=="paused"));
    restore_btn->Enable(free && state=="idle" && !checkpoint_file.empty());
    compare_btn->Enable(free && same && state=="ready" && !edits.empty());
    apply_btn->Enable(free && same && state=="ready" && !edits.empty());
    undo_btn->Enable(can_undo());
    gauge->SetValue(progress?progress->percent.load():0);
    static const std::map<std::string,std::string> labels={{"idle","Ziel wählen und Platte analysieren."},{"running","Analyse läuft …"},
        {"paused","Pausiert"},{"failed","Fehler"},{"ready","Vorschau"},{"stale","Projekt geändert. Neu analysieren."},
        {"applied","Arbeitskopie aktiv"},{"undone","Zurückgesetzt. Bei Bedarf speichern."}};
    std::ostringstream s;
    s<<labels.at(state)<<"\n";
    if(!phase.empty()) s<<(phase=="baseline"?"A · Ausgangsprofil":"B · Vorschlag")<<" wird geslict…\n";
    for(const auto key:{"baseline","candidate"}) if(comparison.contains(key)) {
        const auto& row=comparison.at(key);
        s<<(std::string(key)=="baseline"?"A · Original":"B · Vorschlag")<<"\n"
         <<std::fixed<<std::setprecision(1)<<row.at("seconds").get<double>()/60.<<" min · "
         <<row.at("grams").get<double>()<<" g · "<<row.at("toolchanges").get<int>()<<" Wechsel\n";
    }
    if(comparison.contains("recommendation")) s<<text(comparison,"recommendation")<<"\n";
    if(!history.empty()) s<<"Rückgängig verfügbar: "<<history.size()<<"\n";
    if(!error.empty()) s<<error<<"\n";
    if(state!="idle") for(auto& item:work_goals) if(item.first==goal) s<<item.second<<"\n";
    if(!same && state!="idle") s<<"Ziel geändert. Neu analysieren.\n";
    if(areas.blocks){
        s<<std::fixed<<std::setprecision(1)<<"\nBettkontakt  "<<areas.bed<<" mm²\nSteile Überhänge  "<<areas.steep
         <<" mm²\nWiederverwendet  "<<areas.hits<<" / "<<areas.blocks<<" Abschnitte\n";
        if(!areas.saved) s<<"Zwischenstand konnte nicht gespeichert werden.\n";
    }
    if(!edits.empty()){
        static const std::map<std::string,std::string> names={{"wall_loops","Wandlinien"},{"top_shell_layers","Decklagen"},
            {"layer_height","Schichthöhe (mm)"},{"sparse_infill_density","Fülldichte"},{"precise_outer_wall","Präzise Außenwand"},
            {"brim_type","Randart"},{"brim_width","Randbreite (mm)"},{"bridge_flow","Brückenflussrate"},{"bridge_speed","Brückengeschwindigkeit (mm/s)"}};
        s<<"\nVORHER  →  NACHHER\n";
        for(const auto& e:edits) s<<"\n"<<names.at(text(e,"key"))<<"\n"<<text(e,"before")<<"  →  "<<text(e,"after")<<"\n"<<text(e,"reason")<<"\n";
    } else if(state=="ready") s<<"\nKeine Änderung empfohlen.\n";
    if(!checkpoint_file.empty()) s<<"\nWiederaufnahme · Platte "<<source_plate+1<<"\n"<<checkpoint_file<<"\n";
    if(comparison.contains("deltaSeconds"))
        s<<"B minus A: "<<std::showpos<<comparison.at("deltaSeconds").get<double>()/60.<<" min, "
         <<comparison.at("deltaGrams").get<double>()<<" g"<<std::noshowpos<<"\n";
    if(!copy.empty()) s<<"\nArbeitskopie\n"<<copy<<"\nSicherung\n"<<backup<<"\n";
    s<<"\nAnalyse der aktuellen Platte. Prozessänderungen gelten projektweit. Lokale Überschreibungen bleiben bestehen. Richtwerte vor dem Druck prüfen.";
    details->ChangeValue(work_label(s.str()));details->ShowPosition(0);Layout();
}

// Working copy beside the opened project (e.g. "Probegelenk_KI.3mf"), so Ctrl+S keeps saving where the user works.
// Unsaved projects or folders without write access fall back to <data_dir>/mcp_workspace.
std::string Workspace::place_working_copy() const {
    boost::filesystem::path folder,stem;
    const auto current=into_u8(p.get_project_filename(".3mf"));
    if(!current.empty()) {
        const boost::filesystem::path original(current);
        folder=original.parent_path();
        stem=original.stem();
        boost::system::error_code ec;
        const auto probe=folder/(".bambu-ki-"+work_uuid()+".tmp");
        { std::ofstream test(probe.string()); if(!test) folder.clear(); }
        boost::filesystem::remove(probe,ec);
    }
    if(folder.empty()) {
        folder=boost::filesystem::path(data_dir())/"mcp_workspace";
        stem="KI-"+id;
    }
    boost::filesystem::create_directories(folder);
    std::string base=stem.string();
    if(!boost::algorithm::ends_with(base,"_KI")) base+="_KI";
    auto candidate=folder/(base+".3mf");
    for(int n=2;boost::filesystem::exists(candidate) && n<1000;++n) candidate=folder/(base+"_"+std::to_string(n)+".3mf");
    require(!boost::filesystem::exists(candidate),"Kein freier Dateiname für die Arbeitskopie.");
    return candidate.string();
}

// Keeps the newest 10 analysis starting points ("Start-*.3mf"); the active one is never removed.
void Workspace::prune_checkpoints(const boost::filesystem::path& directory) const {
    boost::system::error_code ec;
    std::vector<std::pair<std::time_t,boost::filesystem::path>> starts;
    for(boost::filesystem::directory_iterator it(directory,ec),end;!ec && it!=end;it.increment(ec)){
        const auto name=it->path().filename().string();
        if(boost::algorithm::starts_with(name,"Start-") && it->path().extension()==".3mf")
            starts.emplace_back(boost::filesystem::last_write_time(it->path(),ec),it->path());
    }
    std::sort(starts.begin(),starts.end(),[](const auto& l,const auto& r){return l.first>r.first;});
    for(size_t i=10;i<starts.size();++i)
        if(starts[i].second.string()!=checkpoint_file) boost::filesystem::remove(starts[i].second,ec);
}

void Workspace::persist(){
    if(checkpoint.empty() || state=="stale") return;
    try {
        Json j=describe();
        j["version"]=2;
        j["stamp"]=checkpoint_stamp;
        j["history"]=history;
        j["preset"]=preset;
        j["before"]=before;
        j["plate"]=source_plate;
        const auto path=journal();
        std::filesystem::create_directories(path.parent_path());
        auto tmp=path;tmp+=work_uuid()+".tmp";
        std::ofstream out(tmp,std::ios::binary);
        out<<j.dump();
        out.close();
        if(!out) throw std::runtime_error("Checkpoint write failed");
        std::filesystem::rename(tmp,path);
    } catch(const std::exception&){error="Auftragszustand konnte nicht gespeichert werden.";}
}

void Workspace::restore(){
    require(state=="idle" && !worker.valid(),"Wiederaufnahme nur in einer frischen Sitzung.");
    const auto path=journal();
    require(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path)<4194304,"Kein gültiger Auftrag gespeichert.");
    std::ifstream in(path,std::ios::binary);
    Json j;in>>j;
    const auto file=text(j,"restoreProject");
    require(j.at("version")==2 && !file.empty() && !text(j,"stamp").empty() &&
            text(j,"stamp")==file_stamp(file),"Projektdatei fehlt oder wurde verändert.");
    if(into_u8(p.get_project_filename(".3mf"))!=file ||
        p.get_partplate_list().get_curr_plate_index()!=j.at("plate").get<int>() || p.is_project_dirty())
        mcp_fail("INVALID_PARAMS","Bitte unveränderte Arbeitsdatei öffnen und Platte "+std::to_string(j.at("plate").get<int>()+1)+" auswählen: "+file);
    const auto saved_goal=text(j,"goal");
    const auto g=std::find_if(work_goals.begin(),work_goals.end(),[&](const auto& pair){return pair.first==saved_goal;});
    require(g!=work_goals.end(),"Ungültiges Ziel");
    auto& config=*mcp_control_tab(Preset::TYPE_PRINT).get_config();
    read_limits(wxGetApp().preset_bundle->full_config_secure());
    auto initial=j.at("before").get<std::map<std::string,std::string>>();
    const std::set<std::string> allowed(work_keys.begin(),work_keys.end());
    auto verify=[&](const Json& list){
        require(list.is_array() && list.size()<=work_keys.size(),"Ungültige Änderungsliste");
        for(const auto& e:list) {
            require(allowed.count(text(e,"key")) && config.has(text(e,"key")),"Ungültige Option");
            for(const auto k:{"before","after"}) {
                auto value=text(e,k);
                require(value.size()<=80 && value.find_first_not_of("0123456789.%+-eE,abcdefghijklmnopqrstuvwxyz_")==std::string::npos,"Ungültiger Prozesswert");
            }
            text(e,"reason");
        }
    };
    verify(j.at("changes"));
    require(j.at("history").is_array() && j.at("history").size()<=20,"Ungültiger Verlauf");
    for(const auto& row:j.at("history")) verify(row.at("edits"));
    auto expected=initial;
    const auto previous=text(j,"state");
    if(previous=="applied") for(const auto& e:j.at("changes")) expected[text(e,"key")]=text(e,"after");
    for(const auto& pair:expected)
        require(allowed.count(pair.first) && config.has(pair.first) && config.opt_serialize(pair.first)==pair.second,
                "Gespeicherte Prozesswerte passen nicht zum Projekt.");
    auto token=text(j,"id");
    require(token.size()==36 && token.find_first_not_of("0123456789abcdef-")==std::string::npos,"Ungültige ID");
    auto& metric=j.at("areasMm2");
    areas.area=metric.at("surface").get<double>();areas.bed=metric.at("contact").get<double>();areas.steep=metric.at("steep").get<double>();
    areas.blocks=j.at("blocks").get<size_t>();areas.hits=j.at("cacheHits").get<size_t>();areas.saved=j.at("checkpointSaved").get<bool>();
    source_plate=j.at("plate").get<int>();before=initial;goal=saved_goal;goals->SetSelection(int(g-work_goals.begin()));
    preset=wxGetApp().preset_bundle->prints.get_edited_preset().name;
    checkpoint=text(j,"checkpoint");checkpoint_file=file;checkpoint_stamp=text(j,"stamp");
    history=j.at("history");id=token;edits=j.at("changes");copy=j.at("workingCopy").get<std::string>();
    backup=j.at("backup").get<std::string>();comparison=j.at("comparison");
    fingerprint=history_guard=identity();
    progress=std::make_shared<WorkProgress>();progress->percent=j.at("progress").get<int>();
    state=previous=="running"?"paused":previous;
    if(state!="applied" && state!="ready" && state!="undone" && state!="paused") state="paused";
    const auto interrupted=j.value("phase",std::string{});
    if(!interrupted.empty()) {
        require((interrupted=="baseline" && state=="ready") || (interrupted=="candidate" && state=="applied"),
                "Vergleichsphase ist ungültig.");
        phase=interrupted=="baseline"?"baseline":"candidate";
        try {start_trial();} catch(...) {phase.clear();child.clear();render();throw;}
    }
    emit("workspace.restored",{{"id",id}});
}

void Workspace::undo_last(){
    require(history_guard==identity(),"Projekt geändert. Rücknahme würde andere Änderungen überschreiben.");
    const auto row=history.back();
    edits=row.at("edits");id=text(row,"id");goal=text(row,"goal");
    preset=wxGetApp().preset_bundle->prints.get_edited_preset().name;
    backup=text(row,"backup");copy=text(row,"copy");
    fingerprint=history_guard;state="applied";
    commit(true);
    history.erase(history.end()-1);
    comparison=Json::object();
    checkpoint_file=backup;
    checkpoint_stamp=file_stamp(backup);
    before.clear();
    auto& config=*mcp_control_tab(Preset::TYPE_PRINT).get_config();
    for(const auto& key:work_keys)
        if(config.has(key)) before[key]=config.opt_serialize(key);
    for(size_t i=0;i<work_goals.size();++i) if(goal==work_goals[i].first) goals->SetSelection(int(i));
}

void Workspace::start_trial(){
    const auto plate=plate_state(p);
    const auto job=start_slice(p,{{"plateIndex",plate.at("selectedIndex")},{"expectedPlateRevision",plate.at("plateRevision")}});
    child=text(job,"jobId");
    timer.Start(125);
    emit("comparison.started",{{"phase",phase},{"jobId",child}});
}

void Workspace::compare_step(){
    auto* job=slice_jobs.find(child);
    if(!job) throw RpcError("STALE_REFERENCE","Slicing-Auftrag ist abgelaufen.");
    if(job->worker_pending || p.background_process().running() || p.is_any_job_running()) return;
    if(job->state!="succeeded" || job->result_id!=slice_result.id || !result_current(p) || identity()!=fingerprint)
        throw RpcError("STALE_REFERENCE","Slicing abgebrochen, fehlgeschlagen oder Projekt geändert. "+job->error_message);
    auto* plate=p.get_partplate_list().get_curr_plate();
    const auto& stats=plate->fff_print()->print_statistics();
    const double seconds=plate->get_slice_result()->print_statistics.modes[0].time;
    const double grams=stats.total_weight;
    require(std::isfinite(seconds) && seconds>0 && std::isfinite(grams) && grams>0,"Keine belastbaren Slicing-Daten.");
    comparison[phase]={{"seconds",seconds},{"grams",grams},{"toolchanges",stats.total_toolchanges},{"reused",job->reused}};
    if(phase=="baseline"){
        auto* canvas=p.get_view3D_canvas3D();
        if(canvas && (canvas->is_dragging() || canvas->get_gizmos_manager().is_in_editing_mode())) return;
        commit(false);
        phase="candidate";
        render();
        persist();
        start_trial();
    } else {
        const double dt=seconds-comparison.at("baseline").at("seconds").get<double>();
        const double dg=grams-comparison.at("baseline").at("grams").get<double>();
        comparison["deltaSeconds"]=dt;comparison["deltaGrams"]=dg;
        comparison["recommendation"]=goal=="time"?(dt<0?"B ist schneller.":"A ist mindestens gleich schnell."):
            goal=="material"?(dg<0?"B spart Material.":"A benötigt höchstens gleich viel Material."):
            (dt<0 && dg<0?"B spart Zeit und Material. Qualität prüfen.":"Qualität und Belastbarkeit am Bauteil prüfen.");
        phase.clear();child.clear();
        emit("comparison.finished",comparison);
    }
    persist();render();
}
