// Included inside McpTools.cpp. The worker receives only immutable geometry.
using WorkClock=std::chrono::steady_clock;
const std::vector<std::pair<std::string,std::string>> work_goals={
    {"auto","Automatische Optimierung"},{"strength","Maximale Stabilität"},
    {"surface","Maximale Oberflächenqualität"},{"time","Minimale Druckzeit"},
    {"material","Minimaler Materialverbrauch"},{"accuracy","Maximale Maßhaltigkeit"}};
struct WorkPart {
    std::shared_ptr<const TriangleMesh> mesh;
    Transform3d transform;
    double bed;
};
struct WorkProgress { std::atomic<bool> pause{false}; std::atomic<int> percent{0}; };
struct WorkAreas {
    double area=0, bed=0, steep=0;
    size_t blocks=0,hits=0;
    bool paused=false,saved=false;
};
WorkAreas measure_parts(const std::vector<WorkPart>& parts,std::shared_ptr<WorkProgress> progress,std::filesystem::path dir) {
    WorkAreas sum;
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
            const auto end=std::min(start+32768,mesh.indices.size());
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
                    if(std::max({std::abs(x.z()-part.bed),std::abs(y.z()-part.bed),std::abs(z.z()-part.bed)})<=.05) a.bed+=len/2;
                    else if(sign*n.z()/len<=-.7071067811865475) a.steep+=len/2;
                }
                if(cache.size()<100000) cache.emplace(key,a);
            }
            sum.area+=a.area;sum.bed+=a.bed;sum.steep+=a.steep;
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
        return {{"id",id},{"state",state},{"goal",goal},{"changes",edits},{"cursor",seq},{"progress",progress?progress->percent.load():0},
            {"areasMm2",{{"surface",areas.area},{"contact",areas.bed},{"steep",areas.steep}}},
            {"blocks",areas.blocks},{"cacheHits",areas.hits},{"checkpointSaved",areas.saved},{"error",error},
            {"workingCopy",copy},{"backup",backup},{"scope","selected plate analysis; global process settings"}};
    }
    void start(std::string choice) {
        require(!worker.valid() && p.printer_technology()==ptFFF && !p.only_gcode_mode() && !p.is_gcode_3mf(),"Editable idle FFF project required");
        auto& plates=p.get_partplate_list();
        int pi=plates.get_curr_plate_index();
        auto* plate=plates.get_plate(pi);
        require(plate && !plate->is_locked(),"Select an unlocked plate");
        std::vector<WorkPart> parts;
        for(size_t oi=0;oi<p.model().objects.size();++oi){
            const auto* obj=p.model().objects[oi];
            for(size_t ii=0;ii<obj->instances.size();++ii){
                const auto* instance=obj->instances[ii];
                if(!obj->printable || !instance->printable || plates.find_instance(int(oi),int(ii))!=pi) continue;
                for(const auto* v:obj->volumes) if(v->is_model_part() && v->mesh_ptr() && v->mesh().facets_count())
                    parts.push_back({v->get_mesh_shared_ptr(),instance->get_matrix()*v->get_matrix(),plate->get_bounding_box().min.z()});
            }
        }
        require(!parts.empty(),"Keine druckbare Geometrie auf der Platte.");
        auto& config=*mcp_control_tab(Preset::TYPE_PRINT).get_config();
        auto full=wxGetApp().preset_bundle->full_config_secure();
        require(!full.has("spiral_mode") || full.opt_serialize("spiral_mode")!="1","Spiralmodus wird nicht unterstützt.");
        auto mark=identity();
        std::map<std::string,std::string> values;
        for(const char* key:{"wall_loops","layer_height","top_shell_layers","precise_outer_wall","sparse_infill_density"})
            if(config.has(key)) values[key]=config.opt_serialize(key);
        nozzle=0;
        if(auto* diam=full.option<ConfigOptionFloats>("nozzle_diameter"))
            for(double d:diam->values) if(d>0 && (!nozzle || d<nozzle)) nozzle=d;
        low=nozzle*.25;high=nozzle*.70;
        if(auto* mins=full.option<ConfigOptionFloats>("min_layer_height"))
            for(double d:mins->values) if(d>0) low=std::max(low,d);
        if(auto* maxs=full.option<ConfigOptionFloats>("max_layer_height"))
            for(double d:maxs->values) if(d>0) high=std::min(high,d);
        auto task=std::make_shared<WorkProgress>();
        worker=std::async(std::launch::async,measure_parts,std::move(parts),task,std::filesystem::u8path(data_dir())/"mcp_advisor");
        progress=task;goal=choice;state="running";id=work_uuid();before=std::move(values);
        fingerprint=std::move(mark);preset=wxGetApp().preset_bundle->prints.get_edited_preset().name;
        areas={};edits=Json::array();copy.clear();backup.clear();error.clear();
        for(size_t i=0;i<work_goals.size();++i) if(goal==work_goals[i].first) goals->SetSelection(int(i));
        wxGetApp().app_config->set("mcp_advisor_goal",goal);
        emit("analysis.started",{{"id",id},{"goal",goal}});
        timer.Start(125);
    }

    void propose(const Json* custom=nullptr) {
        auto candidate=wxGetApp().preset_bundle->full_config_secure();
        Json next=Json::array();
        std::set<std::string> keys;
        auto put=[&](std::string k,double x,std::string why){
            require(before.count(k) && keys.insert(k).second && !why.empty(),"Unknown or repeated key");
            bool ok=k=="layer_height"?nozzle>0 && x>=low && x<=high:
                k=="sparse_infill_density"?x>=0 && x<=100:k=="precise_outer_wall"?x==0 || x==1:
                x==std::floor(x) && x>=1 && x<=20;
            require(ok && std::isfinite(x),"Value outside advisor range");
            std::ostringstream out; out.imbue(std::locale::classic());out<<x;
            if(k=="sparse_infill_density") out<<'%';
            candidate.set_deserialize_strict(k,out.str());
            auto changed=candidate.opt_serialize(k);
            if(changed!=before.at(k)) next.push_back({{"key",k},{"before",before.at(k)},{"after",changed},{"reason",why}});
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
                return s.peek()==std::char_traits<char>::eof()?x:-1.;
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
            const auto dir=boost::filesystem::path(data_dir())/"mcp_workspace";
            boost::filesystem::create_directories(dir);
            auto work=dir/("KI-"+id+".3mf");
            require(!boost::filesystem::exists(work),"Neue Analyse erforderlich");
            backup=mcp_write_project_backup(p);
            copy=work.string();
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
        emit(reverse?"transaction.undone":"transaction.applied",{{"id",id},{"values",values}});
    }
    Json control(const Json& a){
        auto action=text(a,"action");
        if(action=="status") return describe();
        require(!locked,"Workspace busy");
        struct Guard{bool& flag;~Guard(){flag=false;}} guard{locked};
        locked=true;
        if(action=="start") start(text(a,"goal"));
        else if(action=="resume"){
            require(state=="paused" || state=="idle" || state=="failed","Keine pausierte Analyse.");
            if(state=="paused") require(identity()==fingerprint,"Projekt geändert.");
            start(goal);
        } else {
            require(!id.empty() && text(a,"id")==id,"Veraltete Analyse-ID.");
            if(action=="pause"){require(worker.valid(),"Keine laufende Analyse");progress->pause=true;}
            else if(action=="refine"){
                require(state=="ready" && identity()==fingerprint && a.contains("edits"),"Aktuelle Vorschau erforderlich.");
                propose(&a.at("edits"));id=work_uuid();emit("analysis.refined",{{"id",id}});
            } else {
                require(action=="apply" || action=="undo","Invalid action");
                require(text(a,"confirm")== (action=="apply"?"APPLY_SETTINGS":"UNDO_SETTINGS"),"Confirmation required");
                commit(action=="undo");
            }
        }
        render();return describe();
    }
};
void Workspace::tick(){
    if(locked) return;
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
            render();emit("analysis."+state,{{"id",id}});
        } else if(gauge->GetValue()!=percent){gauge->SetValue(percent);emit("analysis.progress",{{"id",id},{"percent",percent}});}
    }
    deliver(false);
    if(!worker.valid() && waiting.empty()) timer.Stop();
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
        {"process",mcp_process_settings_get(p,{{"keys",{"wall_loops","layer_height","sparse_infill_density","top_shell_layers","precise_outer_wall"}}}).at("values")}};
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
    undo_btn=new wxButton(this,wxID_ANY,work_label("Änderungen rückgängig"));
    layout->Add(apply_btn,0,wxEXPAND|wxLEFT|wxRIGHT,gap);
    layout->Add(undo_btn,0,wxALL|wxEXPAND,gap);
    SetSizer(layout);
    auto invoke=[this](std::string action){
        try{
            execute(p,"workspace.control",{{"action",action},{"goal",work_goals.at(size_t(goals->GetSelection())).first},
                {"id",id},{"confirm",action=="apply"?"APPLY_SETTINGS":"UNDO_SETTINGS"}});
        }catch(const std::exception& e){render();wxMessageBox(work_label(e.what()),"KI",wxOK|wxICON_WARNING,this);}
    };
    start_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("start");});
    pause_btn->Bind(wxEVT_BUTTON,[this,invoke](wxCommandEvent&){invoke(state=="running"?"pause":"resume");});
    apply_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("apply");});
    undo_btn->Bind(wxEVT_BUTTON,[invoke](wxCommandEvent&){invoke("undo");});
    goals->Bind(wxEVT_CHOICE,[this](wxCommandEvent&){render();});
    Bind(wxEVT_TIMER,[this](wxTimerEvent&){tick();},timer.GetId());
    render();workspace=this;
}

void Workspace::render(){
    bool running=worker.valid(),same=work_goals.at(size_t(goals->GetSelection())).first==goal;
    goals->Enable(!running);start_btn->Enable(!running);
    pause_btn->SetLabel(running?"Pause":"Fortsetzen");
    pause_btn->Enable(running || (same && (state=="paused" || (state=="idle" && !wxGetApp().app_config->get("mcp_advisor_goal").empty()))));
    apply_btn->Enable(same && state=="ready" && !edits.empty());
    undo_btn->Enable(state=="applied");
    gauge->SetValue(progress?progress->percent.load():0);
    static const std::map<std::string,std::string> labels={{"idle","Ziel wählen und Platte analysieren."},{"running","Analyse läuft …"},
        {"paused","Pausiert"},{"failed","Fehler"},{"ready","Vorschau"},{"stale","Projekt geändert. Neu analysieren."},
        {"applied","Arbeitskopie aktiv"},{"undone","Zurückgesetzt. Bei Bedarf speichern."}};
    std::ostringstream s;
    s<<labels.at(state)<<"\n";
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
            {"layer_height","Schichthöhe (mm)"},{"sparse_infill_density","Fülldichte"},{"precise_outer_wall","Präzise Außenwand"}};
        s<<"\nVORHER  →  NACHHER\n";
        for(const auto& e:edits) s<<"\n"<<names.at(text(e,"key"))<<"\n"<<text(e,"before")<<"  →  "<<text(e,"after")<<"\n"<<text(e,"reason")<<"\n";
    } else if(state=="ready") s<<"\nKeine Änderung empfohlen.\n";
    if(!copy.empty()) s<<"\nArbeitskopie\n"<<copy<<"\nSicherung\n"<<backup<<"\n";
    s<<"\nAnalyse der aktuellen Platte. Prozessänderungen gelten projektweit. Lokale Überschreibungen bleiben bestehen. Richtwerte vor dem Druck prüfen.";
    details->ChangeValue(work_label(s.str()));details->ShowPosition(0);Layout();
}
