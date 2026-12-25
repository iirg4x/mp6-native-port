/* Retail assets that draw a cast shadow as part of the model. A NULL mesh
 * list means that every mesh in that resource is a shadow. Mixed models are
 * matched by both file ID and exact object name when their draw data is ready. */
static void mark_shadow_decals(HSF_DATA *hsf, uint32_t file)
{
    static const char *const m603_stage_a[] = {
        "shadow_a", "shadow_a1", "shadow_a2", "shadow_b", "shadow_c", "shadow_d", NULL
    };
    static const char *const m603_stage_b[] = {"shadow_a", "shadow_a1", "shadow_a2", "shadow_b", NULL};
    static const char *const m613_stage_day[] = {"kage", "kage1", "kage2", "kage3", NULL};
    static const char *const m613_stage_night[] = {
        "kage", "kage1", "kage2", "kage3", "SKage", "SKage1", NULL
    };
    static const char *const m613_results_day[] = {
        "kage", "kage1", "kage2", "kage3", "bolKage", "bolKage2", NULL
    };
    static const char *const m613_results_night[] = {
        "kage", "kage1", "kage2", "kage3", "bolKage", "bolKage2",
        "SKage", "SKage1", "stKage3", NULL
    };
    static const char *const conveyor_stage[] = {
        "kage1", "kage5", "kage6", "kage7", "kage8", "kage9",
        "kage10", "kage11", "kage12", "kage13", "kage14", NULL
    };
    static const char *const beach_umbrella[] = {"parasol_shadow11", NULL};
    static const char *const court_scenery[] = {
        "wankage1", "wankage2", "wankage3", "wankage4", "kage_bus", NULL
    };
    static const char *const m632_stage_a[] = {
        "hakoshadow", "shadowA4", "shadowB4", "shadowC", "shadowD", "shadowG", "stageAshadow", NULL
    };
    static const char *const m632_stage_b[] = {"hakoshadow", "hakoshadow2", NULL};
    static const char *const cannon_arena[] = {
        "633komonoB1Shadow", "633komonoC1shadowA", "633komonoC1shadowB",
        "633komonoD1shadowA", "633komonoD1shadowB",
        "633komonoE1shadow", "633komonoF1shadow", "633komonoG1shadow",
        "633stageShadowF", "stage_shadowB", "stage_shadowC", "stage_shadowD", "stage_shadowE", NULL
    };
    static const char *const cannon_base[] = {"cannonShadow", NULL};
    static const char *const m634_stage[] = {"shadow_a", NULL};
    static const char *const garden[] = {"shadow01", NULL};
    static const char *const seesaw[] = {"seesawShadow01", "seesawShadow02", "seesawShadow03", NULL};
    static const char *const route_car[] = {"CarShadow", NULL};
    static const char *const route_scenery[] = {"kage_b", NULL};
    static const char *const route_stage[] = {"kage", NULL};
    static const char *const shooting_gallery[] = {"kage", "monokage", NULL};
    static const char *const shadow_mesh[] = {"shadow", NULL};
    static const char *const meadow_shadow[] = {"kage", NULL};
    static const char *const barrel_shadows[] = {"T_kageL", "T_kageR", NULL};
    static const char *const m675_seawall[] = {"kage_a", "kage_b", "kage_c", "kage_d", NULL};
    static const char *const m675_parasols[] = {
        "kage_e", "kage_f", "shadow_a", "shadow_c", "shadow_d", NULL
    };
    static const char *const raft_shadow[] = {"ikadakage", NULL};
    static const char *const m676_stage[] = {"Kkage2", "shadow", "shadow1", "shadow2", NULL};
    static const char *const m676_props[] = {"shadow1", NULL};
    static const char *const bridge_shadows[] = {
        "hasikageY", "hasikage1", "hasikageL1", "hasikageLL1",
        "hasikageR1", "hasikageRR1", "hasikageY2", NULL
    };
    static const char *const maze_floor_1[] = {"1Fshadow", NULL};
    static const char *const maze_floor_2[] = {"2Fshadow", NULL};
    static const char *const maze_floor_3[] = {"3Fshadow", NULL};
    static const char *const maze_floor_4[] = {"4Fshadow", NULL};
    static const char *const maze_floor_5[] = {"5Fshadow", NULL};
    static const char *const maze_fence[] = {"wall_amiShadow", NULL};
    static const char *const maze_wall[] = {"wall_dekobokoshadow", NULL};
    static const char *const maze_room[] = {
        "oyamaROOMadd_shadow01", "oyamaROOMadd_shadow02",
        "oyamaROOMkaidan_shadow", "oyamaROOMwall_shadow", NULL
    };
    static const char *const kitchen_wall[] = {"kage_otama", "kage_kanki", NULL};
    static const char *const cake_shadow[] = {"cake_kage", NULL};
    static const char *const monitor_shadow[] = {"tvkage", NULL};
    static const char *const board_w02[] = {
        "CAPkage", "conkage1", "conkage2", "DKkage1", "DKkage2", "DKkage3",
        "f1basekage", "f2basekage", "f2passkage", "f3basekage", "f4basekage",
        "f5basekage1", "f5basekage2", "fankage", "FLkage1", "FLkage2", "FLkage3",
        "FLkage4", "FLkage5", "LCkage5", "PDkage", "PSkage1", "PSkage2",
        "PSkage3", "PSkage4", "STkage1", "STkage2", "STkagebase", "STpasskage",
        "STpasskage1", "TRkage1", "TRkage2", "TRkage3", NULL
    };
    static const char *const board_w03[] = {
        "kage", "kage1", "kage4", "kage5", "kage6", "kage7", "kage8", "kage9",
        "kage10", "kage11", "kage12", "kage14", "kage15", "kage16", "kage17",
        "kage18", "kage19", "kage20", "kage21", "kage26", "kage27", "kage29",
        "kage30", "kage32", "kage33", "kage34", "kage36", "kage39", "kage40", NULL
    };
    static const char *const board_w10[] = {"kage", "kage1", "kage2", NULL};
    static const MeshAssetRole decals[] = {
        {0x3e0000, m603_stage_a}, {0x3e0002, m603_stage_b},
        {0x510000, conveyor_stage},
        {0x560006, NULL},        /* m627 basekage */
        {0x590007, NULL},        /* Stage Fright's moving rows */
        {0x650005, seesaw}, {0x65000f, seesaw},
        {0x660010, NULL},        /* Jump the Gun's cannon operator */
        {0x670019, route_scenery}, {0x67001f, route_scenery},
        {0x67001c, route_stage}, {0x670023, route_stage},
        {0x690006, shooting_gallery},
        {0x860013, m675_parasols},
        {0x8a003d, NULL},
        /* Control Shtick traces the monitor frame onto the checkerboard. */
        {0x8c000b, monitor_shadow},
        {0xd90003, board_w02}, {0xda0003, board_w02},
        {0xdb0001, board_w03}, {0xdc0001, board_w03},
        {0xe30001, board_w10}, {0xe40001, board_w10},
    };

    /* These contacts have no equivalent on their receiving surface in the
     * traced pass. Keep the game's color draw without adding occluders.
     * The other meshes in each asset stay physical. */
    static const MeshAssetRole artwork[] = {
        /* Mowtown's woven baskets and lamp bases need their painted
         * footprints as well as the shadows of their individual parts. */
        {0x480002, m613_stage_day}, {0x480003, m613_stage_night},
        {0x480006, m613_results_day}, {0x480007, m613_results_night},
        /* Cash Flow loads separate copies of the same painted parasol
         * contact on the course and on the results beach, by day and night. */
        {0x520010, beach_umbrella}, {0x520011, beach_umbrella},
        {0x520016, beach_umbrella}, {0x520017, beach_umbrella},
        {0x590011, NULL},        /* Stage Fright's fixed scenery */
        {0x5b0005, m632_stage_a}, {0x5b0007, m632_stage_b},
        /* Ray of Fright's arena trim and the two parts of the cannon base. */
        {0x5c0000, cannon_arena}, {0x5c0010, cannon_base}, {0x5c0011, NULL},
        /* Dust 'til Dawn uses different contact sheets inside and outside. */
        {0x5d000c, NULL}, {0x5d000d, m634_stage}, {0x5d0035, m634_stage},
        /* The distant broccoli in Garden Grab is a billboard. Only the
         * green or blue painted contact anchors it to the path. */
        {0x5e0000, garden}, {0x5e0001, garden},
        /* Jump the Gun scales this landing marker with the runner's height
         * and switches it off between the starting and finishing towers. */
        {0x66000f, NULL},
        /* Rocky Road projects the runners and rocks, but not the cars. */
        {0x670013, route_car}, {0x670014, route_car},
        {0x670015, route_car}, {0x670016, route_car},
        /* Clean Team scales this contact during the descent. The day light
         * is horizontal and the night ledges put the landing in shade. */
        {0x68001c, NULL},
        /* Throw Me a Bone scales wanwan_shadow to 30 percent and moves
         * it with the thrown bone (model54). The Chomp is a separate
         * projected model. Keep this landing marker in both layouts. */
        {0x6d0005, NULL}, {0x6d000a, NULL},
        /* The pillar quads darken the ground by day and emit light at night.
         * The broken pillars have their own matching meshes. */
        {0x6d0002, shadow_mesh}, {0x6d0003, shadow_mesh},
        {0x6d0008, shadow_mesh}, {0x6d0009, shadow_mesh},
        {0x6d000c, shadow_mesh}, {0x6d000d, shadow_mesh},
        {0x6d000e, shadow_mesh}, {0x6d000f, shadow_mesh},
        {0x750009, NULL},        /* T Minus Five's antenna footprints */
        /* Word Herd's individual Goomba contacts and pre-lit orchard. */
        {0x80000c, NULL}, {0x80001a, meadow_shadow}, {0x80001b, meadow_shadow},
        {0x850012, barrel_shadows},
        /* Banana Shake traces the parasols onto the sand. The seawall,
         * barrels on the pier and raft have separate contact drawings. */
        {0x860013, m675_seawall}, {0x860014, shadow_mesh}, {0x860015, raft_shadow},
        {0x870010, m676_stage}, {0x870011, m676_props},
        {0x870013, NULL}, {0x870014, bridge_shadows},
        /* Lab Brats draws the shading along the edges of each maze floor. */
        {0x8a0000, maze_floor_1}, {0x8a0001, maze_floor_2}, {0x8a0002, maze_floor_3},
        {0x8a0003, maze_floor_4}, {0x8a0004, maze_floor_5}, {0x8a0011, maze_fence},
        {0x8a0013, maze_wall}, {0x8a0038, maze_room},
        /* Strawberry Shortfuse's utensils, cake and appliance bases. */
        {0x8b0001, kitchen_wall}, {0x8b0010, cake_shadow}, {0x8b0019, NULL},
        {0x8d0011, court_scenery},
        /* SAF's animated water and reflection panels sample a copy of the
         * scene. They have no opaque surface to trace above the cars. */
        {0xca0003, NULL},
    };
    mark_mesh_asset_role(hsf, file, decals, sizeof(decals) / sizeof(decals[0]), 0,
                         MP6_RT_CONST_SHADOW_DECAL);
    mark_mesh_asset_role(hsf, file, artwork, sizeof(artwork) / sizeof(artwork[0]), 0, MP6_RT_CONST_RASTER_ONLY);
}
