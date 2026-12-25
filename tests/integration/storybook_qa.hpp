// Included in settings_qa.hpp's anonymous namespace. Native GPU and real
// callbacks, isolated config, hidden window, no save/load actions executed.
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
int mp6_settings_qa_ray_tracing(void *windowPtr, std::string_view mode)
{
    using namespace mp6::ui;
    const bool enable = mode == "enable";
    const bool disable = mode == "disable";
    const bool unavailable = mode == "unavailable";
    settings_qa_require(enable || disable || unavailable, "recognized ray tracing probe mode");
    settings_qa_require((SDL_GetWindowFlags(static_cast<SDL_Window *>(windowPtr)) & SDL_WINDOW_HIDDEN) != 0 &&
        std::getenv("MP6_QA_USER_PATH") != nullptr, "ray tracing probe uses a hidden window and isolated preferences");
    settings_qa_require(aurora_rt_shadows_supported() == !unavailable &&
        aurora_rt_ao_supported() == !unavailable, "ray tracing capabilities match the test backend");
    settings_qa_require(mp6_rt_shadows_launch_override() == -1 && mp6_rt_ao_launch_override() == -1 &&
        mp6_rt_gi_launch_override() == -1 && mp6_rt_pbr_launch_override() == -1,
        "ray tracing probe uses the saved preferences");
    settings_qa_require((cfg().rtShadows != 0) == !enable && (mp6_rt_shadows_enabled() != 0) == !enable &&
        (cfg().rtAo != 0) == !enable && (mp6_rt_ao_enabled() != 0) == !enable,
        "ray tracing preferences loaded before opening settings");
    const auto loaded = cfg();

    auto menu = std::make_unique<SettingsProbe>(true);
    auto *probe = menu.get();
    push_document(std::move(menu));
    probe->set_active_tab(kSettingsTabVideo);
    auto *context = probe->document()->GetContext();
    const auto update = [&] { mp6::ui::update(); context->Update(); };
    update();
    const auto key = [&](Rml::Input::KeyIdentifier input) {
        context->ProcessKeyDown(input, 0);
        context->ProcessKeyUp(input, 0);
        update();
    };
    const auto check = [&](const char *label, std::initializer_list<const char *> rasterModes,
                           int Mp6LauncherConfig::*setting, int Mp6LauncherConfig::*fallback,
                           int (*enabled)(), int (*otherEnabled)()) {
        auto *row = probe->root()->QuerySelector(fmt::format(".setting-row[data-title='{}']", label));
        auto *value = row ? row->QuerySelector("value") : nullptr;
        settings_qa_require(value != nullptr, fmt::format("{} is in Picture", label).c_str());
        const int otherBefore = otherEnabled();
        int raster = cfg().*fallback;
        const int lastRaster = int(rasterModes.size()) - 1;
        const char *const *labels = rasterModes.begin();
        settings_qa_require(value->GetInnerRML() == (enable || unavailable ? labels[raster] : "Ray Traced") &&
            !row->IsPseudoClassSet("disabled") && row->Focus(),
            fmt::format("{} displays the loaded mode and accepts focus", label).c_str());
        update();
        if (unavailable) {
            settings_qa_require(row->GetAttribute<bool>("data-can-left", false) == (raster > 0) &&
                row->GetAttribute<bool>("data-can-right", false) == (raster < lastRaster) && enabled(),
                fmt::format("{} keeps its saved mode and offers only raster choices", label).c_str());
            key(Rml::Input::KI_DELETE);
            settings_qa_require(!enabled() && cfg().*fallback == 0 && value->GetInnerRML() == labels[0] &&
                otherEnabled() == otherBefore, fmt::format("{} resets independently", label).c_str());
            return;
        }
        if (enable) {
            while (raster < lastRaster) {
                key(Rml::Input::KI_RIGHT);
                ++raster;
                settings_qa_require(!enabled() && cfg().*fallback == raster && value->GetInnerRML() == labels[raster],
                    fmt::format("{} retains its raster choices", label).c_str());
            }
        }
        key(enable ? Rml::Input::KI_RIGHT : Rml::Input::KI_LEFT);
        settings_qa_require((cfg().*setting != 0) == enable && (enabled() != 0) == enable &&
            cfg().*fallback == lastRaster && value->GetInnerRML() == (enable ? "Ray Traced" : labels[lastRaster]) &&
            otherEnabled() == otherBefore,
            fmt::format("keyboard updates {} independently", label).c_str());
        if (enable) {
            settings_qa_require(!row->GetAttribute<bool>("data-can-right", true),
                fmt::format("Ray Traced is the last {} choice", label).c_str());
        }
    };
    auto *shadow = probe->root()->QuerySelector(".setting-row[data-title='Shadow Quality']");
    auto *shadowValue = shadow ? shadow->QuerySelector("value") : nullptr;
    auto *lighting = probe->root()->QuerySelector(".setting-row[data-title='Lighting']");
    settings_qa_require(shadowValue != nullptr && lighting != nullptr, "Picture shows Lighting and Shadow Quality");
    const auto checkMap = [&] {
        const auto label = loaded.shadowQuality < 4 ? fmt::format("{}x", loaded.shadowQuality)
            : fmt::format("{}x {}", loaded.shadowQuality, cfg().shadowSoft ? "Soft" : "Sharp");
        settings_qa_require(shadowValue->GetInnerRML() == label &&
            cfg().shadowQuality == loaded.shadowQuality && mp6_enh_shadow_quality() == loaded.shadowQuality &&
            shadow->GetAttribute<bool>("data-can-left", false) == (loaded.shadowQuality != 1) &&
            shadow->GetAttribute<bool>("data-can-right", false) == (loaded.shadowQuality != 16 || !cfg().shadowSoft),
            "shadow map selection and arrows match the saved raster quality");
    };
    const auto checkEdges = [&](bool soft) {
        settings_qa_require(shadowValue->GetInnerRML() == (soft ? "Soft" : "Sharp") &&
            bool(cfg().shadowSoft) == soft && bool(mp6_shadow_soft_edges()) == soft &&
            cfg().shadowQuality == loaded.shadowQuality && mp6_rt_shadows_enabled() &&
            shadow->GetAttribute<bool>("data-can-left", false) == soft &&
            shadow->GetAttribute<bool>("data-can-right", false) == !soft,
            soft ? "Ray Traced selects live Soft edges with Sharp to its left"
                 : "Ray Traced selects live Sharp edges with Soft to its right");
    };
    auto *gi = probe->root()->QuerySelector(".setting-row[data-title='Global Illumination']");
    auto *giValue = gi ? gi->QuerySelector("value") : nullptr;
    auto *pbr = probe->root()->QuerySelector(".setting-row[data-title='PBR Materials']");
    auto *pbrValue = pbr ? pbr->QuerySelector("value") : nullptr;
    const auto checkPbr = [&](bool available) {
        const bool active = available && cfg().rtPbr;
        settings_qa_require(pbrValue && pbr->IsPseudoClassSet("disabled") == !available &&
            pbrValue->GetInnerRML() == (active ? "On" : "Off") &&
            (!available || (mp6_rt_pbr_enabled() != 0) == active),
            "PBR Materials follows the active GI mode");
    };
    const auto checkGi = [&](bool available) {
        const bool active = available && cfg().rtGi;
        settings_qa_require(giValue && gi->IsPseudoClassSet("disabled") == !available &&
            giValue->GetInnerRML() == (active ? "On" : "Off") &&
            (!available || (mp6_rt_gi_enabled() != 0) == active),
            "Global Illumination follows Ray Traced lighting availability");
        checkPbr(active);
    };
    checkGi(disable);
    if (disable) checkEdges(loaded.shadowSoft != 0);
    else checkMap();
    check("Lighting", {"Original", "Per-pixel"}, &Mp6LauncherConfig::rtShadows,
        &Mp6LauncherConfig::perPixelLighting, mp6_rt_shadows_enabled, mp6_rt_ao_enabled);
    checkGi(enable);
    if (enable) {
        settings_qa_require(gi->Focus(), "Global Illumination accepts focus");
        update();
        key(Rml::Input::KI_RIGHT);
        settings_qa_require(cfg().rtGi && mp6_rt_gi_enabled() && !mp6_rt_ao_enabled(),
            "Global Illumination updates live without enabling ambient occlusion");
        checkPbr(true);
        settings_qa_require(pbr->Focus(), "PBR Materials accepts focus with GI");
        update();
        key(Rml::Input::KI_RIGHT);
        checkPbr(true);
        settings_qa_require(cfg().rtPbr && mp6_rt_pbr_enabled(), "PBR Materials updates live");
        key(Rml::Input::KI_DELETE);
        settings_qa_require(!cfg().rtPbr && !mp6_rt_pbr_enabled(), "PBR Materials resets to Off");
        key(Rml::Input::KI_RIGHT);
        settings_qa_require(gi->Focus(), "Global Illumination remains focusable with PBR Materials");
        update();
        key(Rml::Input::KI_DELETE);
        settings_qa_require(!cfg().rtGi && !mp6_rt_gi_enabled() && cfg().rtPbr && !mp6_rt_pbr_enabled(),
            "Resetting GI suspends PBR Materials and remembers the selection");
        checkPbr(false);
        key(Rml::Input::KI_RIGHT);
        checkGi(true);
        settings_qa_require(shadow->Focus(), "Shadow Quality receives focus after selecting Ray Traced");
        update();
        checkEdges(loaded.shadowSoft != 0);
        if (!loaded.shadowSoft) key(Rml::Input::KI_RIGHT);
        key(Rml::Input::KI_LEFT);
        checkEdges(false);
        key(Rml::Input::KI_RIGHT);
        checkEdges(true);
        key(Rml::Input::KI_LEFT);
        key(Rml::Input::KI_DELETE);
        checkEdges(true);
        settings_qa_require(lighting->Focus(), "Lighting remains focusable after changing shadow edges");
        update();
        key(Rml::Input::KI_LEFT);
        settings_qa_require(!mp6_rt_shadows_enabled() && !mp6_rt_gi_enabled() && cfg().rtGi,
            "Per-pixel suspends GI and remembers its preference");
        checkGi(false);
        checkMap();
        key(Rml::Input::KI_RIGHT);
        checkEdges(true);
        checkGi(true);
    } else {
        checkMap();
    }
    check("Ambient Occlusion", {"Off", "Subtle", "Strong"}, &Mp6LauncherConfig::rtAo,
        &Mp6LauncherConfig::ambientOcclusion, mp6_rt_ao_enabled, mp6_rt_shadows_enabled);
    settings_qa_require(mp6_enh_ambient_occlusion() == cfg().ambientOcclusion, "screen-space AO fallback stays published");
    if (enable) {
        settings_qa_require(enh_preset_current() == MP6_ENH_PRESET_CUSTOM, "ray-traced modes mark the picture Custom");
        const auto selected = cfg();
        enh_preset_apply(MP6_ENH_PRESET_MODERN_PLUS);
        cfg_save();
        settings_qa_require(!mp6_rt_shadows_enabled() && !mp6_rt_ao_enabled() && !cfg().rtGi && !cfg().rtPbr &&
            cfg().perPixelLighting && mp6_enh_ambient_occlusion() == 0 &&
            enh_preset_current() == MP6_ENH_PRESET_MODERN_PLUS,
            "Modern Plus returns to Per-pixel lighting and turns ambient occlusion Off");
        cfg() = selected;
        cfg_save();
    }
    if (unavailable) {
        cfg() = loaded;
        cfg_save();
    }
    printf("[SETTINGS-QA] RAY TRACING COMPLETE\n");
    fflush(stdout);
    return 1;
}
#endif

int mp6_settings_qa_run(void *windowPtr)
{
    try {
        using namespace mp6::ui;
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
        if (const char *mode = std::getenv("MP6_QA_RT_SETTINGS")) {
            return mp6_settings_qa_ray_tracing(windowPtr, mode);
        }
#endif
        const auto milliseconds=[](Uint64 since){return double(SDL_GetTicksNS()-since)/1e6;};
        mp6_refresh_content_state();
        mp6::audio::update_menu_sounds("",1.f);
        settings_qa_require(!mp6::audio::menu_sounds_ready(),"no linked disc has no UI sounds");
        mp6::audio::update_menu_sounds(mp6_menu_music_root().c_str(),1.f);
        settings_qa_require(mp6::audio::menu_sounds_ready(),"four real UI sounds preload before input");
        for(auto cue:{mp6::audio::MenuSound::Move,mp6::audio::MenuSound::Confirm,mp6::audio::MenuSound::Accept,mp6::audio::MenuSound::Cancel})mp6::audio::play_menu_sound(cue);
        settings_qa_require(mp6::audio::menu_sounds_played()==4,"all four cues queue through separate dummy audio streams");
        {
            mp6::audio::MenuMusic music;
            music.update("",1.f);
            settings_qa_require(!music.playing(),"no linked disc stays silent");
            const auto audioStart=SDL_GetTicksNS();
            music.update(mp6_menu_music_root().c_str(),.35f);
            printf("[SETTINGS-PERF] first-audio %.3f ms\n",milliseconds(audioStart));
            settings_qa_require(music.playing() && music.track_count()==6 && music.queued_frames()>0 &&
                                    music.queued_frames()<=3u*3584u,
                "launcher music decodes and queues only six linked-disc idle tracks");
            const auto startFrames=music.queued_frames();
            const auto first=music.current_track();
            settings_qa_require(first==2||first==3||first==4||first==6||first==7||first==92,
                "launcher selects an approved idle track");
            music.update(mp6_menu_music_root().c_str(),0.f);
            settings_qa_require(music.queued_frames()>startFrames,"menu music continues buffering over later frames");
            settings_qa_require(music.playing() && music.current_track()==first,"master mute does not restart menu music");
            music.update("",1.f);
            settings_qa_require(!music.playing() && music.track_count()==0,"unlink closes menu music");
            music.update("missing-menu-music-fixture",1.f);
            settings_qa_require(!music.playing(),"missing bank stays silent");
            music.update(mp6_menu_music_root().c_str(),1.f);
            settings_qa_require(music.playing(),"relink resumes menu music");
        }
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
        std::puts("[SETTINGS-QA] layout=touch");
#else
        std::puts("[SETTINGS-QA] layout=desktop");
#endif
        cfg().menuMotion=0;
        const auto createStart=SDL_GetTicksNS();
        auto menu=std::make_unique<SettingsProbe>();auto* probe=menu.get();push_document(std::move(menu));
        printf("[SETTINGS-PERF] construct-show %.3f ms\n",milliseconds(createStart));
        auto* context=probe->document()->GetContext();
        auto* renderer=static_cast<aurora::rmlui::WebGPURenderInterface *>(Rml::GetRenderInterface());
        int width=1440,height=900;float dpi=1;
        unsigned frameNumber=0;
        const char* firstGameFrame=nullptr;
        auto frame=[&](const char* capture=nullptr,int frames=3){
            aurora::rmlui::set_ui_scale(dpi);
            settings_qa_require(SDL_SetWindowSize(static_cast<SDL_Window *>(windowPtr),width,height),"hidden viewport resize");
            auto target=aurora::webgpu::create_render_texture(width,height,false);
            for(int i=0;i<frames;++i){aurora_update();if(!aurora_begin_frame())throw std::runtime_error("hidden frame unavailable");
                context->SetDimensions({width,height});context->SetDensityIndependentPixelRatio(dpi);
                const auto updateStart=SDL_GetTicksNS();
                mp6::ui::update();context->Update();renderer->SetWindowSize({width,height});
                const double updateMs=milliseconds(updateStart);
                renderer->BeginFrame(target,aurora::webgpu::present_source(),aurora::rmlui::BaseLayerContent::Transparent);
                const auto renderStart=SDL_GetTicksNS();
                context->Render();const double renderMs=milliseconds(renderStart);
                renderer->EndFrame();aurora_end_frame();
                if(frameNumber<3)printf("[SETTINGS-PERF] frame %u update=%.3f render=%.3f ms\n",frameNumber,updateMs,renderMs);
                if (firstGameFrame) {
                    printf("[SETTINGS-PERF] game-%s update=%.3f render=%.3f ms\n",
                           firstGameFrame, updateMs, renderMs);
                    firstGameFrame=nullptr;
                }
                // A generous cold-open budget catches the original ~334ms PNG
                // decode/upload hitch without asserting a machine-specific FPS.
                if(frameNumber==0)settings_qa_require(renderMs<50,"first settings render stays below 50ms");
                ++frameNumber;}
            if(capture)settings_qa_capture(target,capture);
            // SDL may clamp a deliberately tiny/portrait hidden window. Restore
            // the capture viewport before DOM-bound assertions and hit tests.
            context->SetDimensions({width,height});context->SetDensityIndependentPixelRatio(dpi);context->Update();
        };
        auto key=[&](Rml::Input::KeyIdentifier k){context->ProcessKeyDown(k,0);context->ProcessKeyUp(k,0);};
        auto row=[&](const char* name){Rml::ElementList rows;probe->root()->QuerySelectorAll(rows,".setting-row");
            for(auto* r:rows)if(r->GetAttribute<Rml::String>("data-title","")==name)return r;
            throw std::runtime_error(name);};
        auto click=[&](float x,float y,int side=-1){
            if(side>=0){float f=std::clamp((x-20-side*816)/816,0.f,1.f),g=side?1-f:f;float v=g*255;int lo=int(v),hi=std::min(255,lo+1);
                auto a=storybook_art::profile[lo],b=storybook_art::profile[hi];float top=a.top+(b.top-a.top)*(v-lo),bottom=a.bottom+(b.bottom-a.bottom)*(v-lo);
                y=82+top+(y-82)*(bottom-top)/779;const float drop=27*std::pow(g,10.f);y+=drop*(1-(y-82)/779);}
            const auto point=storybook_geometry::fit_book(float(width),float(height)).project({x,y});
            int px=int(point.x),py=int(point.y);
            auto* hit=context->GetElementAtPoint({float(px),float(py)});
            settings_qa_require(hit&&hit->GetTagName()=="storybook-view","visible mesh receives pointer input");
            settings_qa_require(hit->GetComputedValues().focus()!=Rml::Style::Focus::None,"mesh receives click focus");
            context->ProcessMouseMove(px,py,0);context->ProcessMouseButtonDown(0,0);context->ProcessMouseButtonUp(0,0);
        };
        auto visibleElement=[&](const char* selector)->Rml::Element*{
            for(int i=0;i<context->GetNumDocuments();++i){auto* d=context->GetDocument(i);
                if(d->IsVisible())if(auto* e=d->QuerySelector(selector))return e;}
            return nullptr;
        };
        frame("native-picture.ppm");
        settings_qa_require(settings_presenting() && !visibleElement("shaders[open]"),
                            "shader progress keeps chapter tabs clear");
        settings_qa_require(probe->book()!=nullptr,"native storybook mounted");
        Rml::ElementList tabs;probe->root()->QuerySelectorAll(tabs,"tab");
        settings_qa_require(tabs.size()==kSettingsChapterCount,"platform-specific chapter count");
        auto* first=probe->root()->QuerySelector(".setting-row");
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
        constexpr auto firstSetting = "Preset";
        constexpr auto firstGroup = "Preset";
#else
        constexpr auto firstSetting = "Window Mode";
        constexpr auto firstGroup = "Display";
#endif
        settings_qa_require(first == row(firstSetting) && first->GetAttribute<Rml::String>("data-group","") == firstGroup,
                            "Picture opens on the first control available on this platform");
        settings_qa_require(probe->root()->QuerySelector(".current-row")==first,"first row owns cursor");
        width=1280;height=720;frame("native-picture-720p.ppm");
        width=2560;height=1440;dpi=2;frame("native-picture-hidpi.ppm");
        width=1280;height=960;dpi=1;frame("native-picture-4x3.ppm");
        const auto checkFit=[&](){const auto fit=storybook_geometry::fit_book(float(width),float(height));
            const auto corner=fit.project({1672,941});const auto mapped=probe->book()->design_point(corner.x,corner.y);
            settings_qa_require(std::abs(mapped.x-1672)<.01f&&std::abs(mapped.y-941)<.01f,"centered book hit testing matches uniform render projection");
            const auto center=probe->book()->design_point(width/2.f,height/2.f);
            settings_qa_require(std::abs(center.x-836)<.01f&&std::abs(center.y-470.5f)<.01f,"book remains centered across window aspects");};
        checkFit();
        width=1920;height=820;frame("native-picture-ultrawide.ppm");
        checkFit();
        click(300,165,0);frame();settings_qa_require(probe->root()->QuerySelector(".current-row")==first,"ultrawide pointer follows centered book");
        width=1440;height=900;dpi=1;
        probe->set_active_tab(kSettingsTabAudio);probe->focus_content();frame("native-sound.ppm");
        const int standardWidth=width,standardHeight=height;const float standardDpi=dpi;
        // Keep the cache probe on the hidden window's actual aspect ratio. SDL may
        // enforce a platform-specific ratio; changing that policy here leaks into
        // the later portrait/modal navigation checks.
        int cacheWidth=0,cacheHeight=0;
        settings_qa_require(SDL_GetWindowSizeInPixels(static_cast<SDL_Window *>(windowPtr),&cacheWidth,&cacheHeight)
            &&cacheWidth>0&&cacheHeight>0,"storybook cache QA reads the native hidden viewport");
        const int alternateCacheWidth=std::max(1,cacheWidth*3/4);
        const int alternateCacheHeight=std::max(1,cacheHeight*3/4);
        const int originalMasterVolume=cfg().masterVolume,originalSfxVoices=cfg().sfxVoices;
        width=cacheWidth;height=cacheHeight;dpi=1;frame(nullptr,1);
        auto* volume=row("Master Volume");volume->Focus();frame(nullptr,1);
        auto* effectsForCache=row("More Sound Effects");
        const auto steadyGeometry=probe->book()->geometry_build_count();
        const auto steadyText=probe->book()->text_generation_count();
        for(int i=0;i<5;++i)frame(nullptr,1);
        settings_qa_require(probe->book()->geometry_build_count()==steadyGeometry,
            "motion-off storybook geometry builds plateau on stable frames");
        settings_qa_require(probe->book()->text_generation_count()==steadyText,
            "motion-off storybook text generations plateau on stable frames");
        const auto controllerButton=[&](SDL_GamepadButton button){
            SDL_Event event{};event.type=SDL_EVENT_GAMEPAD_BUTTON_DOWN;
            event.gbutton.which=0x7fffffffu;event.gbutton.button=button;
            mp6::ui::handle_event(event);
            event.type=SDL_EVENT_GAMEPAD_BUTTON_UP;mp6::ui::handle_event(event);
        };
        const auto volumeDescription=probe->book()->state().description;
        controllerButton(SDL_GAMEPAD_BUTTON_DPAD_DOWN);frame(nullptr,1);
        settings_qa_require(probe->root()->QuerySelector(".current-row")==row("Music Volume"),
            "controller D-pad moves semantic focus after idle");
        settings_qa_require(probe->book()->state().selected==1 &&
            probe->book()->state().description!=volumeDescription &&
            probe->book()->geometry_build_count()>steadyGeometry,
            "controller D-pad redraws book cursor and description after idle");
        controllerButton(SDL_GAMEPAD_BUTTON_DPAD_UP);frame(nullptr,1);
        settings_qa_require(probe->book()->state().selected==0 &&
            probe->book()->state().description==volumeDescription,
            "controller D-pad return restores book cursor and description");
        SDL_Event stick{};stick.type=SDL_EVENT_GAMEPAD_AXIS_MOTION;
        stick.gaxis.which=0x7fffffffu;stick.gaxis.axis=SDL_GAMEPAD_AXIS_LEFTY;
        stick.gaxis.value=24000;mp6::ui::handle_event(stick);
        stick.gaxis.value=0;mp6::ui::handle_event(stick);frame(nullptr,1);
        settings_qa_require(probe->book()->state().selected==1,
            "controller stick updates rendered book selection");
        key(Rml::Input::KI_UP);frame(nullptr,1);
        settings_qa_require(probe->book()->state().selected==0 &&
            probe->book()->state().description==volumeDescription,
            "keyboard updates rendered book selection without other invalidation");
        const auto inputGeometry=probe->book()->geometry_build_count();
        const auto inputText=probe->book()->text_generation_count();
        for(int i=0;i<5;++i)frame(nullptr,1);
        settings_qa_require(probe->book()->geometry_build_count()==inputGeometry &&
            probe->book()->text_generation_count()==inputText,
            "controller navigation leaves idle book caches intact");
        const auto selectedGeometry=probe->book()->geometry_build_count();
        const auto selectedValueBefore=volume->GetInnerRML();
        cfg().masterVolume=cfg().masterVolume==100?95:100;
        frame(nullptr,1);
        settings_qa_require(volume->GetInnerRML()!=selectedValueBefore,
            "selected external config value reaches storybook text");
        settings_qa_require(probe->book()->geometry_build_count()>selectedGeometry,
            "selected config change redraws retained storybook geometry");
        const auto nonselectedGeometry=probe->book()->geometry_build_count();
        const auto nonselectedValueBefore=effectsForCache->GetInnerRML();
        cfg().sfxVoices=cfg().sfxVoices==32?16:32;
        frame(nullptr,1);
        settings_qa_require(effectsForCache->GetInnerRML()!=nonselectedValueBefore,
            "nonselected external config value reaches storybook text");
        settings_qa_require(probe->book()->geometry_build_count()>nonselectedGeometry,
            "nonselected config change redraws retained storybook geometry");
        const auto textCacheAtRest=probe->book()->text_cache_count();
        size_t maxTextCache=textCacheAtRest;
        for(int i=0;i<8;++i){
            width=i%2?alternateCacheWidth:cacheWidth;
            height=i%2?alternateCacheHeight:cacheHeight;dpi=i%2?1.f:2.f;
            frame(nullptr,1);maxTextCache=std::max(maxTextCache,probe->book()->text_cache_count());
        }
        width=cacheWidth;height=cacheHeight;dpi=1;frame(nullptr,1);
        settings_qa_require(maxTextCache<=textCacheAtRest+16,
            "storybook text/scene cache stays bounded across repeated resize");
        settings_qa_require(probe->book()->text_cache_count()<=textCacheAtRest+16,
            "storybook text cache remains bounded after returning to the base scale");
        cfg().masterVolume=originalMasterVolume;cfg().sfxVoices=originalSfxVoices;
        width=standardWidth;height=standardHeight;dpi=standardDpi;frame(nullptr,1);
        cfg().masterVolume=100;frame();key(Rml::Input::KI_LEFT);
        settings_qa_require(cfg().masterVolume==95,"native volume keyboard step");
        cfg().masterVolume=0;frame();
        settings_qa_require(!volume->GetAttribute<bool>("data-can-left",true)&&volume->GetAttribute<bool>("data-can-right",false),"volume minimum disables only left arrow");
        key(Rml::Input::KI_LEFT);settings_qa_require(cfg().masterVolume==0,"volume lower bound");
        cfg().masterVolume=100;frame();
        settings_qa_require(volume->GetAttribute<bool>("data-can-left",false)&&!volume->GetAttribute<bool>("data-can-right",true),"volume maximum disables only right arrow");
        const auto soundsBefore=mp6::audio::menu_sounds_played();
        key(Rml::Input::KI_RIGHT);settings_qa_require(cfg().masterVolume==100,"volume upper bound");
        settings_qa_require(mp6::audio::menu_sounds_played()==soundsBefore,"blocked value change is silent");
        frame();click(555,212,0);settings_qa_require(cfg().masterVolume==95,"warped left arrow applies real volume");
        frame();click(756,212,0);settings_qa_require(cfg().masterVolume==100,"warped right arrow applies real volume");
        auto* effects=row("More Sound Effects");effects->Focus();cfg().sfxVoices=32;frame();key(Rml::Input::KI_RETURN);
        settings_qa_require(cfg().sfxVoices==16,"choose toggles real setting");
        volume->Focus();frame();click(350,470,0);settings_qa_require(cfg().sfxVoices==32,"single click focuses and activates row");
        frame("native-sound-selected.ppm");
        SDL_Event pad{};pad.type=SDL_EVENT_GAMEPAD_BUTTON_DOWN;pad.gbutton.which=0x7fffffffu;pad.gbutton.button=SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER;mp6::ui::handle_event(pad);
        pad.type=SDL_EVENT_GAMEPAD_BUTTON_UP;mp6::ui::handle_event(pad);frame();
        auto* selected=probe->root()->QuerySelector("tab:selected span");
        settings_qa_require(selected&&selected->GetInnerRML()==(kSettingsChapterCount==4?"Game":"Controls"),"controller shoulder changes chapter");
        click(593,60);frame();selected=probe->root()->QuerySelector("tab:selected span");
        settings_qa_require(selected&&selected->GetInnerRML()=="Sound","chapter tab opens its chapter");
        probe->set_active_tab(kSettingsTabVideo);probe->focus_content();frame();
        click(540,652,0);frame("native-picture-page2.ppm");
        {Rml::ElementList pageRows;probe->root()->QuerySelectorAll(pageRows,".setting-row");
            const size_t second=size_t(probe->book()->state().page_begin(1));
            settings_qa_require(second>0&&pageRows.size()>second&&probe->root()->QuerySelector(".current-row")==pageRows[second],"page navigation focuses the second page");}
        click(540,652,0);frame("native-picture-page3.ppm");click(400,652,0);frame();
        click(400,652,0);frame();settings_qa_require(probe->root()->QuerySelector(".current-row")==row(firstSetting),"page navigation returns to the first Picture control");
        row("Ambient Occlusion")->Focus();cfg().ambientOcclusion=0;frame();
        auto* ao=row("Ambient Occlusion");
        const bool rayTracedAo =
#if defined(_WIN32) && !defined(MP6_SETTINGS_TOUCH_QA)
            aurora_rt_ao_supported();
#else
            false;
#endif
        settings_qa_require(!ao->GetAttribute<bool>("data-can-left",true),"enum first option disables left arrow");
        key(Rml::Input::KI_LEFT);settings_qa_require(cfg().ambientOcclusion==0,"enum never wraps below first option");
        cfg().ambientOcclusion=2;frame();
        settings_qa_require(ao->GetAttribute<bool>("data-can-right",false)==rayTracedAo,"AO offers Ray Traced on supported hardware");
        if (!rayTracedAo) {
            key(Rml::Input::KI_RIGHT);settings_qa_require(cfg().ambientOcclusion==2,"enum never wraps above last option");
        }
        cfg().ambientOcclusion=0;frame();
        const auto choiceBefore=ao->GetInnerRML();
        key(Rml::Input::KI_RETURN);frame("native-inline-choice.ppm");
        settings_qa_require(!probe->root()->IsClassSet("detail-open")&&probe->visible(),"Confirm never opens a detailed picker");
        settings_qa_require(ao->GetInnerRML()!=choiceBefore,"Confirm cycles the inline choice");
        key(Rml::Input::KI_LEFT);frame();
        settings_qa_require(ao->GetInnerRML()==choiceBefore,"left arrow reverses inline choice");
        // Reset, the page groups and the value strip.
        cfg().ambientOcclusion=2;frame();
        {const auto& book=probe->book()->state();
            settings_qa_require(book.canReset&&book.rows[book.selected].modified,"changed row offers Reset");
            settings_qa_require(book.before=="Subtle"&&book.after==(rayTracedAo?"Ray Traced":""),"value strip names the neighbouring choices");
            settings_qa_require(book.pages.size()>1 && book.headings.size()>1 && book.headings[0].title==firstGroup &&
                                book.headings[1].page==0, "Picture groups print under ruled headings");
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
            settings_qa_require(book.headings[1].title=="Look" && book.rows[0].label=="Picture Preset",
                                "touch Picture starts with the preset and look controls");
#else
            settings_qa_require(book.headings[1].title=="Preset" && book.rows.size()>=5 &&
                                book.rows[3].group=="Display" && book.rows[4].label=="Picture Preset",
                                "display controls and the preset share the first desktop page");
#endif
        }
        auto writes = settingsQaWrites;
        key(Rml::Input::KI_DELETE);frame();
        settings_qa_require(cfg().ambientOcclusion == 0 && !probe->book()->state().canReset &&
                            settingsQaWrites == writes + 1, "Reset saves a choice once");
        key(Rml::Input::KI_DELETE);frame();
        settings_qa_require(cfg().ambientOcclusion == 0 && settingsQaWrites == writes + 1,
                            "Reset leaves a default value alone without writing");
        probe->set_active_tab(kSettingsTabAudio);probe->focus_content();cfg().masterVolume=40;frame();
        writes = settingsQaWrites;
        key(Rml::Input::KI_DELETE);frame();
        settings_qa_require(cfg().masterVolume == 100 && settingsQaWrites == writes + 1,
                            "Reset saves a slider once");
        row("Music Volume")->Focus();cfg().musicVolume=100;frame();key(Rml::Input::KI_LEFT);frame();
        settings_qa_require(cfg().musicVolume==95&&cfg().masterVolume==100,"music volume steps on its own");
        key(Rml::Input::KI_DELETE);frame();settings_qa_require(cfg().musicVolume==100,"Reset restores the music volume");
        row("More Sound Effects")->Focus();cfg().sfxVoices=16;frame();
        if(!probe->book()->state().canReset){cfg().sfxVoices=32;frame();}
        const int changedVoices = cfg().sfxVoices;
        writes = settingsQaWrites;
        key(Rml::Input::KI_DELETE);frame();
        settings_qa_require(cfg().sfxVoices != changedVoices && !probe->book()->state().canReset &&
                            settingsQaWrites == writes + 1, "Reset saves a switch once");
        cfg().sfxVoices=32;
        probe->set_active_tab(kSettingsTabControls);probe->focus_content();frame("native-controls.ppm");
        settings_qa_require(!probe->root()->QuerySelector("pane.settings-detail") &&
                            !probe->root()->QuerySelector("choice-step"),
                            "printed choices do not allocate a hidden picker or duplicate arrows");
#if defined(__ANDROID__) || defined(MP6_SETTINGS_TOUCH_QA)
        {
            const auto previousTouch = cfg().touch;
            cfg().touch.size = 125;
            cfg().touch.x[3] = 475;
            auto *reset = row("Reset Touch Controls");
            settings_qa_require(reset && reset->Focus(), "touch reset is reachable");
            frame();
            const auto openReset = [&] {
                key(Rml::Input::KI_RETURN);
                frame();
                settings_qa_require(dynamic_cast<Modal *>(top_document()) && cfg().touch.size == 125,
                                    "opening reset needs a separate confirmation");
            };
            openReset();
            key(Rml::Input::KI_ESCAPE);
            SDL_Delay(270);
            frame();
            settings_qa_require(cfg().touch.size == 125 && cfg().touch.x[3] == 475 && top_document() == probe,
                                "cancel preserves custom touch positions and size");
            reset->Focus();
            frame();
            openReset();
            key(Rml::Input::KI_RIGHT);
            key(Rml::Input::KI_RETURN);
            SDL_Delay(270);
            frame();
            const auto defaults = mp6_touch_defaults();
            settings_qa_require(top_document() == probe && cfg().touch.size == defaults.size &&
                                cfg().touch.x[3] == defaults.x[3], "confirmation restores touch defaults");
            cfg().touch = previousTouch;
            cfg_save();
        }
#endif
#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
        {const auto& book=probe->book()->state();
            settings_qa_require(book.rows.size()==12&&book.rows[0].value=="W A S D"&&!book.rows[0].adjustable,"desktop Controls lists the keyboard keys");
            settings_qa_require(!book.canReset,"key rows offer no Reset");
            settings_qa_require(book.pages.size()==3&&book.headings.size()==3&&book.headings[1].title=="Buttons","key list is grouped under headings");}
#endif
#if !defined(__ANDROID__) && !defined(MP6_SETTINGS_TOUCH_QA)
        probe->set_active_tab(kSettingsTabVideo);row("Window Size")->Focus();frame("native-picture-display.ppm");
#endif
        probe->set_active_tab(kSettingsTabGame);probe->focus_content();frame("native-game.ppm");
        probe->set_active_tab(kSettingsTabAdvanced);probe->focus_content();frame("native-extras.ppm");
        width=900;height=420;frame("native-landscape.ppm");
        width=1440;height=900;cfg().menuMotion=1;frame();
        probe->set_active_tab(kSettingsTabVideo);probe->focus_content();mp6::ui::update();
        // Readback can outlast a 280ms transition on a throttled hidden GPU.
        // Assert its start before waiting for GPU work, not after the capture.
        settings_qa_require(probe->book()->turning(),"native page turn begins");
        frame("native-turn-start.ppm",1);
        SDL_Delay(65);frame("native-turn-middle.ppm",1);SDL_Delay(285);frame("native-turn-landed.ppm");
        settings_qa_require(!probe->book()->turning(),"native page turn settles");
        probe->set_active_tab(kSettingsTabAudio);probe->focus_content();frame();
        width=1280;height=960;frame("native-turn-resize.ppm");SDL_Delay(285);frame("native-turn-forward-landed.ppm");
        settings_qa_require(!probe->book()->turning(),"resizing in flight settles within 300ms");
        probe->set_active_tab(kSettingsTabVideo);probe->focus_content();frame();
        SDL_Delay(285);frame();
        // The available rows depend on the display, GPU and platform. Check
        // every step against the real controls up to the first page boundary.
        const int boundary = probe->book()->state().page_begin(1);
        Rml::ElementList pictureRows;
        probe->root()->QuerySelectorAll(pictureRows, "pane.settings-list .setting-row");
        settings_qa_require(boundary > 1 && pictureRows.size() == probe->book()->state().rows.size() &&
            probe->book()->state().selected == 0, "animated navigation starts on the first Picture row");
        int target = 0;
        do {
            while (++target < int(pictureRows.size()) && pictureRows[target]->IsPseudoClassSet("disabled")) {}
            settings_qa_require(target < int(pictureRows.size()), "next enabled Picture row exists");
            controllerButton(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
            mp6::ui::update();
            const int actual = probe->book()->state().selected;
            if (actual != target)
                std::fprintf(stderr, "[SETTINGS-QA] expected row %d, got %d, boundary %d\n", target, actual, boundary);
            settings_qa_require(actual == target && pictureRows[target]->IsClassSet("current-row"),
                "controller navigation updates animated book selection");
            settings_qa_require(probe->book()->turning() == (target >= boundary),
                "controller navigation starts a page turn only across a page boundary");
        } while (target < boundary);
        SDL_Delay(285);frame();
        settings_qa_require(!probe->book()->turning()&&probe->book()->state().selected==target,
            "controller page turn lands on the selected row");
        cfg().menuMotion=0;frame();probe->set_active_tab(kSettingsTabAudio);probe->focus_content();frame();
        settings_qa_require(!probe->book()->turning(),"animation opt-out is immediate");
        click(548,905);frame(); // Footer Choose: volume has no destructive action.
        key(Rml::Input::KI_DOWN);frame();settings_qa_require(probe->root()->QuerySelector(".current-row")==row("Music Volume"),"keyboard continues after footer click");
        click(610,770,0);key(Rml::Input::KI_UP);frame();settings_qa_require(probe->root()->QuerySelector(".current-row")==row("Master Volume"),"blank paper preserves keyboard focus");
        probe->hide(false);
        settings_qa_require(!probe->visible() && !probe->presenting() && !probe->document()->IsVisible(),
                            "quiet close releases input and presentation immediately");
        probe->show();frame();settings_qa_require(probe->visible(),"rapid reopen");
        cfg().menuMotion=1;const auto exitStart=SDL_GetTicksNS();probe->hide(false);
        settings_qa_require(!probe->visible() && probe->presenting() && probe->document()->IsVisible(),
                            "outro releases input but retains presentation");
        const int beforeClose=cfg().masterVolume;key(Rml::Input::KI_LEFT);
        settings_qa_require(cfg().masterVolume==beforeClose,"outro blocks settings changes");
        // Capture against the transition start, not accumulating GPU readback
        // delays between landmarks. These include each spring's overshoot.
        const auto frameAt=[&](Uint64 start,double at,const char* capture){
            const auto elapsed=milliseconds(start);
            if(elapsed<at)SDL_Delay(Uint32(at-elapsed));
            frame(capture,1);
        };
        frameAt(exitStart,120,"native-outro-spring.ppm");
        frameAt(exitStart,200,"native-outro.ppm");
        frameAt(exitStart,540,"native-outro-background.ppm");frameAt(exitStart,820,nullptr);
        settings_qa_require(!probe->presenting() && !probe->document()->IsVisible(),
                            "finished outro releases presentation");
        const auto introStart=SDL_GetTicksNS();probe->show();
        frameAt(introStart,24,"native-intro-first-frame.ppm");frameAt(introStart,164,"native-intro-sky.ppm");
        const auto slideBuilds = probe->book()->geometry_build_count();
        const auto slideReuse = probe->book()->geometry_reuse_count();
        const auto slideText = probe->book()->text_generation_count();
        frameAt(introStart,394,"native-intro-book.ppm");
        settings_qa_require(probe->book()->geometry_reuse_count() - slideReuse >
                            probe->book()->geometry_build_count() - slideBuilds,
                            "sliding spread reuses more geometry than it builds");
        settings_qa_require(probe->book()->text_generation_count() == slideText,
                            "sliding spread does not regenerate its text");
        frameAt(introStart,650,"native-intro-interactive.ppm");
        settings_qa_require(!probe->book()->entering(),"book interactive within doubled 600ms intro");
        frameAt(introStart,742,"native-intro-brighton-spring.ppm");frameAt(introStart,962,"native-intro-twila-spring.ppm");
        frameAt(introStart,1120,"native-intro-hosts.ppm");frameAt(introStart,1400,"native-intro-landed.ppm");
        probe->hide(false);probe->show();frame();SDL_Delay(245);frame();
        settings_qa_require(probe->visible()&&probe->document()->IsVisible(),"reopen cancels pending outro");
        for(int i=0;i<6;++i){
            SDL_Delay(35);const double before=probe->book()->presentation_progress();probe->hide(false);
            settings_qa_require(std::abs(before-probe->book()->presentation_progress())<.015,"close reverses from current book pose");
            frame(nullptr,1);SDL_Delay(35);const double closing=probe->book()->presentation_progress();probe->show();
            settings_qa_require(std::abs(closing-probe->book()->presentation_progress())<.015,"F10 reopen preserves partially closed pose");
            frame(i==5?"native-reversed-open.ppm":nullptr,1);
        }
        cfg().menuMotion=0;frame();
        probe->hide(false);
        {
            auto cold=std::make_unique<SettingsProbe>(true);
            auto* raw=cold.get();
            firstGameFrame="cold";
            push_document(std::move(cold));
            frame(nullptr,1);
            raw->hide(true);
            frame(nullptr,1);
        }
        struct HiddenGameProbe : SettingsProbe {
            HiddenGameProbe() : SettingsProbe(true) {}
            bool focus() override {
                if (!document()->IsVisible()) ++hiddenFocus;
                return SettingsProbe::focus();
            }
            int hiddenFocus = 0;
        };
        auto game=std::make_unique<HiddenGameProbe>();
        auto* hiddenGame=game.get();
        probe=game.get();
        const auto oldFocus=context->GetFocusElement();
        const auto oldDimensions=context->GetDimensions();
        const auto oldDensity=context->GetDensityIndependentPixelRatio();
        const auto oldDocuments=context->GetNumDocuments();
        unsigned char gameConfig[sizeof(cfg())];
        std::memcpy(gameConfig,&cfg(),sizeof(cfg()));
        const auto prepareAt=SDL_GetTicksNS();
        game->prepare_for_game();
        printf("[SETTINGS-PERF] prepare-game %.3f ms\n",milliseconds(prepareAt));
        settings_qa_require(!game->presenting() && context->GetFocusElement()==oldFocus &&
                            context->GetNumDocuments()==oldDocuments && context->GetDimensions()==oldDimensions &&
                            context->GetDensityIndependentPixelRatio()==oldDensity &&
                            !std::memcmp(gameConfig,&cfg(),sizeof(cfg())),
                            "in-game preparation preserves visibility, focus, documents, viewport and preferences");
        settings_qa_require(probe->book()->text_cache_count()>0 && probe->book()->geometry_build_count()>0,
                            "the in-game document owns prepared text and geometry");
        const auto reuseBeforeShow=probe->book()->geometry_reuse_count();
        const auto builtBeforeShow=probe->book()->geometry_build_count();
        const auto textBeforeShow=probe->book()->text_generation_count();
        const auto stateBeforeShow=probe->book()->state();
        push_document(std::move(game),false);
        frame(nullptr,2);
        settings_qa_require(hiddenGame->hiddenFocus==0 && !probe->presenting() &&
                            probe->book()->geometry_build_count()==builtBeforeShow,
                            "hidden game menu stays out of focus and render work");
        firstGameFrame="prepared";
        probe->show();
        frame(nullptr,1);
        printf("[SETTINGS-PERF] first-open retained=%zu built=%zu text=%zu state=%d\n",
               probe->book()->geometry_reuse_count()-reuseBeforeShow,
               probe->book()->geometry_build_count()-builtBeforeShow,
               probe->book()->text_generation_count()-textBeforeShow,
               probe->book()->state()==stateBeforeShow);
        settings_qa_require(probe->book()->geometry_reuse_count()>reuseBeforeShow,
                            "first open reuses the prepared in-game book");
        settings_qa_require(probe->book()->state()==stateBeforeShow &&
                            probe->book()->text_generation_count()==textBeforeShow,
                            "unchanged preferences reuse the prepared values, help and text on first focus");
        probe->set_active_tab(kSettingsTabGame);frame("native-save-slots.ppm");
        Rml::ElementList slots;probe->root()->QuerySelectorAll(slots,"pane.settings-list button");int numbered=0;std::set<Rml::String> names;
        for(auto* slot:slots){auto name=slot->GetAttribute<Rml::String>("data-title","");settings_qa_require(names.insert(name).second,"save actions remain unambiguous");if(name.find("Slot ")!=Rml::String::npos)++numbered;}
        settings_qa_require(numbered==10,"five save/load pairs preserved without execution");
        probe->hide(false);
        const std::string linkedRoot=cfg().contentRoot;
        snprintf(cfg().contentRoot,sizeof(cfg().contentRoot),"missing-first-launch-fixture");
        auto launcher=std::make_unique<PrelaunchProbe>();auto* home=launcher.get();push_document(std::move(launcher));
        width=1440;height=900;dpi=1;frame();SDL_Delay(240);frame("launcher-link-dialog.ppm");
        const auto linkDialog=[&](){for(int i=0;i<context->GetNumDocuments();++i){auto* doc=context->GetDocument(i);
            if(doc->IsVisible())if(auto* dialog=doc->QuerySelector("window.content-link[open]"))return dialog;}return static_cast<Rml::Element*>(nullptr);};
        auto* linking=linkDialog();
        settings_qa_require(linking&&!home->visible()&&dynamic_cast<ContentSetup*>(top_document()),"first launch automatically presents disc linking");
        Rml::ElementList choices;linking->QuerySelectorAll(choices,"button");
        settings_qa_require(choices.size()==3&&choices[0]->GetInnerRML().find("Disc Image")!=Rml::String::npos&&
            choices[1]->GetInnerRML().find("Folder")!=Rml::String::npos,"linking offers image folder and dismissal without opening a system picker");
        width=900;height=420;frame("launcher-link-dialog-small.ppm");
        const auto checkDialog=[&](){
            settings_qa_require(!visibleElement("shaders[open]"),"shader progress keeps the import dialog clear");
            const auto pos=linking->GetAbsoluteOffset();
            const auto right=pos.x+linking->GetOffsetWidth();
            const auto bottom=pos.y+linking->GetOffsetHeight();
            settings_qa_require(pos.x>=0&&pos.y>=0&&right<=width+1&&bottom<=height+1,
                "entire first-launch dialog fits the window");
            for(auto* button:choices){
                const auto p=button->GetAbsoluteOffset();
                printf("[SETTINGS-QA] viewport %dx%d @%.2f, dialog %.1f %.1f .. %.1f %.1f, action %.1f %.1f .. %.1f %.1f\n",
                       width,height,dpi,pos.x,pos.y,right,bottom,p.x,p.y,
                       p.x+button->GetOffsetWidth(),p.y+button->GetOffsetHeight());
                fflush(stdout);
                settings_qa_require(p.x>=pos.x&&p.y>=pos.y&&p.x+button->GetOffsetWidth()<=right+1&&
                    p.y+button->GetOffsetHeight()<=bottom+1&&button->GetOffsetHeight()>=44*dpi-1,
                    "each first-launch action fits inside the dialog with a full touch target");
                auto* hit=context->GetElementAtPoint({p.x+button->GetOffsetWidth()*.5f,p.y+button->GetOffsetHeight()*.5f});
                while(hit&&hit!=button)hit=hit->GetParentNode();
                settings_qa_require(hit==button,"each first-launch action receives touch at its center");
            }
        };
        checkDialog();
        dpi=2;width=1560;height=720;frame("launcher-link-dialog-phone.ppm");checkDialog();
        width=1136;height=640;frame("launcher-link-dialog-short.ppm");checkDialog();
        dpi=1;
        width=390;height=720;frame("launcher-link-dialog-portrait.ppm");
        checkDialog();
        choices[2]->Focus();key(Rml::Input::KI_RETURN);SDL_Delay(240);frame();
        settings_qa_require(home->visible()&&!linkDialog()&&!content_ready(),"dismissal returns to unlinked launcher without reopening dialog");
        width=1440;height=900;frame("launcher-no-disc.ppm");
        Rml::ElementList actions;home->document()->QuerySelectorAll(actions,"#menu-list button");
        settings_qa_require(actions.size()==3&&actions[0]->GetInnerRML().find("Select Game")!=Rml::String::npos,"unlinked launcher retains Select Game");
        click(360,340,0);frame();SDL_Delay(240);frame();
        settings_qa_require(linkDialog()!=nullptr,"Select Game reopens linking dialog");
        key(Rml::Input::KI_ESCAPE);SDL_Delay(240);frame();
        snprintf(cfg().contentRoot,sizeof(cfg().contentRoot),"%s",linkedRoot.c_str());home->show();frame("launcher-linked.ppm");
        settings_qa_require(content_ready()&&!linkDialog()&&actions[0]->GetInnerRML().find("Play")!=Rml::String::npos,"linking refreshes launcher to Play without restart");
        key(Rml::Input::KI_DOWN);frame("launcher-settings-selected.ppm");
        settings_qa_require(context->GetFocusElement()==actions[1],"launcher keyboard moves the single selection");
        const auto contentGeneration=g_contentStateGeneration;
        const auto launchDocuments=context->GetNumDocuments();
        cfg().menuMotion=1;click(360,452,0);frame("launcher-settings-no-intro.ppm",1);
        settings_qa_require(!home->visible()&&dynamic_cast<SettingsWindow*>(top_document()),"launcher pointer opens real Settings");
        settings_qa_require(context->GetNumDocuments()==launchDocuments,"opening Settings reuses the prepared launcher document");
        const auto activeBook=[&](){return dynamic_cast<StorybookView*>(context->GetFocusElement()->GetOwnerDocument()->QuerySelector("storybook-view"));};
        settings_qa_require(activeBook()&&!activeBook()->entering(),"launcher Settings does not replay scenery or book intro with motion enabled");
        settings_qa_require(activeBook()->turning()&&activeBook()->handing_off(),"launcher Settings flips from the actual opening spread");
        auto* handoff=activeBook();const auto handoffStart=SDL_GetTicksNS();
        const auto writesBeforeHandoff=settingsQaWrites;
        key(Rml::Input::KI_E);key(Rml::Input::KI_RIGHT);frame(nullptr,1);
        settings_qa_require(activeBook()==handoff&&handoff->handing_off()&&settingsQaWrites==writesBeforeHandoff,"handoff blocks accidental changes while its page is turning");
        frameAt(handoffStart,55,"launcher-settings-flip-early.ppm");
        frameAt(handoffStart,120,"launcher-settings-flip-middle.ppm");
        frameAt(handoffStart,215,"launcher-settings-flip-late.ppm");
        frameAt(handoffStart,300,"launcher-settings-flip-settled.ppm");
        settings_qa_require(!handoff->turning()&&!handoff->handing_off(),"launcher Settings page flip completes within 300ms");
        frameAt(handoffStart,900,"launcher-settings-chapters-settled.ppm");
        for(int i=0;i<kSettingsChapterCount;++i)settings_qa_require(handoff->chapter_offset(i)==0,"staggered chapter springs settle after the quick page turn");
        key(Rml::Input::KI_ESCAPE);frame("launcher-settings-return.ppm",1);
        settings_qa_require(home->visible(),"closing launcher Settings returns without a book outro");
        settings_qa_require(top_document()==home&&context->GetNumDocuments()==launchDocuments,
            "hidden Settings stays ready without intercepting launcher input");
        settings_qa_require(g_contentStateGeneration==contentGeneration,"Back from Settings does not rescan the disc");
        actions[1]->Focus();key(Rml::Input::KI_RETURN);frame(nullptr,1);
        settings_qa_require(dynamic_cast<SettingsWindow*>(top_document())&&activeBook()&&!activeBook()->entering(),"keyboard reopening Settings also preserves the open book");
        settings_qa_require(activeBook()==handoff,"keyboard and pointer share one settings document");
        settings_qa_require(activeBook()->turning(),"keyboard opening also turns the page");
        key(Rml::Input::KI_ESCAPE);frame();settings_qa_require(home->visible(),"Back can cancel a handoff immediately");cfg().menuMotion=0;
        actions[1]->Focus();key(Rml::Input::KI_RETURN);frame();
        settings_qa_require(activeBook()&&!activeBook()->turning()&&activeBook()->chapter_offset(0)==0,"motion disabled skips the page flip and chapter springs");
        auto *launcherSettings=dynamic_cast<SettingsWindow*>(top_document());
        settings_qa_require(launcherSettings&&launcherSettings->set_active_tab(kSettingsTabGame),
            "reused launcher settings can switch to Game");
        frame();
        key(Rml::Input::KI_RETURN);frame();SDL_Delay(240);frame();
        settings_qa_require(linkDialog()&&dynamic_cast<ContentSetup*>(top_document()),
            "Select Game inside Settings opens the content dialog");
        key(Rml::Input::KI_ESCAPE);frame();SDL_Delay(240);frame();
        settings_qa_require(!linkDialog()&&top_document()==launcherSettings&&launcherSettings->visible()&&!home->visible(),
            "a nested dialog restores Settings before the welcome page");
        key(Rml::Input::KI_ESCAPE);frame();
        settings_qa_require(home->visible()&&top_document()==home,"a second Back restores the welcome page");
        width=1280;height=960;frame("launcher-4x3.ppm");
        width=1920;height=820;frame("launcher-ultrawide.ppm");
        width=2560;height=1440;dpi=2;frame("launcher-hidpi.ppm");
        width=900;height=420;dpi=1;frame("launcher-landscape.ppm");
        // Shared surfaces must not fall back to the former blue/cyan UI.
        // Pump RCSS transitions at a real cadence (RmlUi caps large time steps).
        auto settle=[&](){for(int i=0;i<16;++i){SDL_Delay(20);frame(nullptr,1);}};
        auto paperCheck=[&](const char* selector){auto* e=visibleElement(selector);
            if (!e||e->GetOffsetWidth()<=0||e->GetOffsetHeight()<=0)
                fprintf(stderr,"[SETTINGS-QA] Missing or empty surface: %s\n",selector);
            settings_qa_require(e&&e->GetOffsetWidth()>0&&e->GetOffsetHeight()>0,"auxiliary UI surface is visible");
            settings_qa_require(e->GetProperty<Rml::Colourb>("background-color")==Rml::Colourb(255,249,231),
                "auxiliary surfaces use opaque storybook paper");
            auto p=e->GetAbsoluteOffset(Rml::BoxArea::Border);
            printf("[SETTINGS-QA] surface %s rect %.1f %.1f %.1f %.1f viewport %d %d\n",selector,p.x,p.y,e->GetOffsetWidth(),e->GetOffsetHeight(),width,height);fflush(stdout);
            settings_qa_require(p.x>=-1&&p.y>=-1&&p.x+e->GetOffsetWidth()<=width+1&&p.y+e->GetOffsetHeight()<=height+1,
                "auxiliary panel stays inside viewport");return e;
        };
        const int oldFps=cfg().showFps,oldCorner=cfg().fpsCorner;
        // The counter discards the partial window on enable. Pump frames
        // through the first real sample before checking its size or position.
        const auto enableCounter=[&](int corner){
            cfg().showFps=0;frame(nullptr,1);
            settings_qa_require(!visibleElement("fps[open]"),"turning the FPS counter off removes the badge");
            cfg().showFps=1;cfg().fpsCorner=corner;frame(nullptr,1);
            settings_qa_require(!visibleElement("fps[open]"),"the counter starts without a stale FPS reading");
            const auto start=SDL_GetTicks();
            while(!visibleElement("fps[open]")&&SDL_GetTicks()-start<2000){SDL_Delay(16);frame(nullptr,1);}
            settings_qa_require(visibleElement("fps[open]")!=nullptr,"the first full sample opens the FPS badge");
        };
        width=1440;height=900;enableCounter(1);
        frame("ui-fps-badge.ppm");paperCheck("fps[open]");
        cfg().showFps=oldFps;cfg().fpsCorner=oldCorner;
        width=1440;height=900;settle();frame("ui-controller-notice.ppm");
        paperCheck("toast.controller-warning");
        push_toast({"achievement","Party milestone","A new entry for your storybook.",std::chrono::seconds(5)});
        settle();frame("ui-achievement-notice.ppm");paperCheck("toast.achievement");
        get_toasts().clear();settle();
        push_document(std::make_unique<Modal>(Modal::Props{
            .title="Return to launcher?",.bodyRml="Your settings are saved automatically.<br/><span class='tip'>You can return to the party later.</span>",
            .actions={{"Keep playing",[](Modal& m){m.pop();}},{"Return",[](Modal& m){m.pop();}}},.icon="question-mark"}));
        settle();frame("ui-confirm-dialog.ppm");paperCheck("window.modal");
        width=390;height=720;frame("ui-confirm-dialog-portrait.ppm");paperCheck("window.modal");
        const auto logFocus=[&](const char* phase){auto* focused=context->GetFocusElement();
            printf("[SETTINGS-QA] modal %s focus tag=%s id=%s text=%s\n",phase,
                focused?focused->GetTagName().c_str():"<none>",focused?focused->GetId().c_str():"",
                focused?focused->GetInnerRML().c_str():"");fflush(stdout);};
        // Buttons take focus from a hovering pointer, so park it before testing the keys.
        context->ProcessMouseMove(width-2,2,0);frame();
        logFocus("before-right");key(Rml::Input::KI_RIGHT);frame();logFocus("after-right");
        auto* focusedAction=context->GetFocusElement();
        settings_qa_require(focusedAction&&focusedAction->GetInnerRML().find("Return")!=Rml::String::npos,
            "paper dialog preserves keyboard action navigation");
        key(Rml::Input::KI_ESCAPE);settle();frame("ui-confirm-dismissed.ppm");
        settings_qa_require(!visibleElement("window.modal[open]")&&!dynamic_cast<Modal*>(top_document()),
            "paper dialog preserves Cancel and releases input");
        width=1440;height=900;frame();
        mp6_console_set_available(1); // Only this isolated UI harness.
        auto& console=push_document(std::make_unique<Console>());
        mp6_console_log("Storybook UI verification: console text remains readable.");
        mp6_console_toggle_log();frame("ui-console.ppm");paperCheck("cmdbar");paperCheck("output");
        mp6_console_set_overlay(MP6_CONSOLE_PANEL_UNIT,1);
        mp6_console_set_overlay(MP6_CONSOLE_PANEL_GAME,1);
        frame("ui-stat-panels.ppm");paperCheck("statunit");paperCheck("statpanel");
        mp6_console_clear_overlays();mp6_console_close();console.pop();frame();
        width=640;height=480;
        auto profilerMenu=std::make_unique<SettingsProbe>(true);
        auto *profilerProbe=profilerMenu.get();
        push_document(std::move(profilerMenu));frame();
        auto *fpsRow=profilerProbe->root()->QuerySelector(".setting-row[data-title='Show FPS Counter']");
        auto *profilerRow=profilerProbe->root()->QuerySelector(".setting-row[data-title='Performance Profiler']");
        auto *profilerValue=profilerRow?profilerRow->QuerySelector("value"):nullptr;
        settings_qa_require(fpsRow&&profilerValue&&fpsRow->Focus(),"in-game Picture shows the profiler beside the FPS counter");
        frame(nullptr,1);key(Rml::Input::KI_DOWN);frame(nullptr,1);
        settings_qa_require(profilerRow->IsClassSet("current-row"),"keyboard reaches the profiler from the FPS counter at 640x480");
        key(Rml::Input::KI_RIGHT);frame("ui-profiler-settings-4x3.ppm");
        settings_qa_require(mp6_console_overlay(MP6_CONSOLE_PANEL_PROFILER)&&profilerValue->GetInnerRML()=="On",
            "the in-game switch latches the profiler");
        mp6_console_exec("stat profiler");frame();
        settings_qa_require(profilerValue->GetInnerRML()=="Off","the profiler switch reflects console changes");
        key(Rml::Input::KI_RETURN);frame();
        settings_qa_require(mp6_console_overlay(MP6_CONSOLE_PANEL_PROFILER),"Choose toggles the profiler");
        profilerProbe->pop();frame();
        enableCounter(0);
        frame("ui-profiler-4x3.ppm");
        auto *profilerPanel=paperCheck("statpanel[panel=profiler]");
        auto *fpsBadge=paperCheck("fps[open]");
        settings_qa_require(profilerPanel->GetAbsoluteTop()>=fpsBadge->GetAbsoluteTop()+fpsBadge->GetOffsetHeight(),
            "the live profiler clears the FPS badge");
        settings_qa_require(!mp6_console_captures_input(),"the live profiler leaves game input available");
        mp6_console_exec("stat none");frame();
        settings_qa_require(!visibleElement("statpanel[panel=profiler]"),"stat none removes the profiler");
        cfg().showFps=oldFps;cfg().fpsCorner=oldCorner;
        mp6_console_set_available(0);frame();home->show();frame();
        width=1440;height=900;cfg().menuMotion=1;actions[0]->Focus();frame();key(Rml::Input::KI_RETURN);
        settings_qa_require(!play_requested()&&home->pending_close(),"Play waits for the book outro");
        frame("launcher-outro.ppm",1);SDL_Delay(830);frame();
        settings_qa_require(play_requested(),"launcher Play hands off after outro");
        settings_qa_require(context->GetNumDocuments()<launchDocuments,"Play releases the prelaunch settings document");
        mp6::ui::s_playRequested=false;
        printf("[SETTINGS-QA] COMPLETE\n");fflush(stdout);return 1;
    }catch(const std::exception& e){fprintf(stderr,"[SETTINGS-QA] FAIL %s\n",e.what());fflush(stderr);std::exit(9);}
}
