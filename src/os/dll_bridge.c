/* REL loader bridge, and the DVD entry points for all other disc data.
 *
 * On hardware omDLLLink reads a .rel from disc and OSLink relocates it and
 * patches its prolog/epilog. Here the overlays are linked into the image (each
 * one's _prolog/_epilog renamed per TU by build.py), so:
 *   - DVDOpen recognizes "dll/xxx.rel" paths (include/ovl_table.h) and
 *     returns a synthetic file the size of an OSModuleHeader;
 *   - DVDRead* fills a zeroed header tagged with a sentinel id;
 *   - OSLink writes the real linked prolog/epilog into it and returns TRUE.
 * Every other path goes to the extracted disc (src/dvd/dvd_files.c); missing
 * files return "not found", and game/dvd.c's OSPanic reports them. */
#include "dolphin.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif
#include "game/object.h"
#include "game/audio.h"
#include "game/process.h"
#include "game/mgdata.h"
#include "game/charman.h"
#include "game/board/main.h" /* forced board loads: party setup */
#include "game/flag.h"
#include "mp6_shim_log.h"
#include "mp6_dvd_files.h"
#include "mp6_boot.h"
#include "mp6_events.h" /* dll.bound game event, see mp6_dll_bridge_report_bound */
#include "mp6_minigame.h"
#include "mp6_diag.h" /* MP6_TEST_FRAND_SEED */

/* Aurora's scene pipeline sets (include/aurora/gfx.h; headless: no-op stub
 * in src/null/shims_manual.c). Declared here because that header's C half
 * needs <stdbool.h>, the same seam console_stats.c uses. */
extern void aurora_set_pipeline_scene(uint32_t scene);

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>

typedef void (*VoidFunc)(void);

/* The decompiled DLLs' renamed prolog/epilog (see tools/build.py) and
 * ctors/dtors arrays. On real hardware these are linker-synthesized
 * static-initializer tables and empty for this plain-C code, but a real REL
 * is also loaded fresh on every visit. A native overlay stays linked, so each
 * module's prolog loop (`for (ctor = _ctors; *ctor != 0; ctor++)`) runs its
 * src/rel_state reset (include/mp6_rel_state.h) to restore that. */
extern int bootDll_prolog(void);
extern void bootDll_epilog(void);
extern void mp6_boot_reset(void);
const VoidFunc bootDll_ctors[] = { mp6_boot_reset, 0 };
const VoidFunc bootDll_dtors[] = { 0 };

extern int selmenuDll_prolog(void);
extern void selmenuDll_epilog(void);
extern void mp6_selmenu_reset(void);
const VoidFunc selmenuDll_ctors[] = { mp6_selmenu_reset, 0 };
const VoidFunc selmenuDll_dtors[] = { 0 };

extern int fileselDll_prolog(void);
extern void fileselDll_epilog(void);
extern void mp6_filesel_reset(void);
const VoidFunc fileselDll_ctors[] = { mp6_filesel_reset, 0 };
const VoidFunc fileselDll_dtors[] = { 0 };

/* mdseldll -- mode select, the overlay file-select unconditionally
 * proceeds to (omOvlCallEx(0x5d, ...) = ovl_table.h index 93). Compiled
 * from the decomp's src/REL/mdseldll/mdsel.c and bound for real, exactly
 * like the other overlays; same -D rename scheme (tools/build.py
 * REL_SOURCES) for the shared _prolog/_epilog/_ctors/_dtors/ObjectSetup
 * names. */
extern int mdselDll_prolog(void);
extern void mdselDll_epilog(void);
extern void mp6_mdsel_reset(void);
const VoidFunc mdselDll_ctors[] = { mp6_mdsel_reset, 0 };
const VoidFunc mdselDll_dtors[] = { 0 };

/* mdpartydll -- party-mode setup, the overlay mode select's own "Party
 * Mode" confirm proceeds to (mdsel.c: omOvlCall(DLL_mdpartydll, 0, 0) =
 * ovl_table.h index 91). Compiled from the decomp's
 * src/REL/mdpartydll/{mdparty.c,stage.c} and bound for real, exactly like
 * the other overlays; same -D rename scheme (tools/build.py REL_SOURCES)
 * for the shared _prolog/_epilog/_ctors/_dtors/ObjectSetup names. See
 * this port's own board_stub.c placeholder. */
extern int mdpartyDll_prolog(void);
extern void mdpartyDll_epilog(void);
extern void mp6_mdparty_reset(void);
const VoidFunc mdpartyDll_ctors[] = { mp6_mdparty_reset, 0 };
const VoidFunc mdpartyDll_dtors[] = { 0 };

/* Recovered party-results lifecycle; no unavailable-overlay return. */
extern int mdpresultDll_prolog(void);
extern void mdpresultDll_epilog(void);
extern void mp6_mdpresult_reset(void);
const VoidFunc mdpresultDll_ctors[] = { mp6_mdpresult_reset, 0 };
const VoidFunc mdpresultDll_dtors[] = { 0 };

/* w01Dll -- Towering Treetop. The recovered world01.c is linked into the
 * native image and retains the real REL lifecycle: its prolog walks this
 * module-local ctor table and calls its renamed ObjectSetup, which registers
 * MB1_Create/MB1_Kill with the shared board runtime. */
extern int w01Dll_prolog(void);
extern void w01Dll_epilog(void);
extern void w01Dll_ObjectSetup(void);
extern void mp6_w01_reset(void);
const VoidFunc w01Dll_ctors[] = { mp6_w01_reset, 0 };
const VoidFunc w01Dll_dtors[] = { 0 };

/* Keep the recovered minigame/menu-mode lifecycle in one inventory. The
 * fields used by the runtime table are {path, prolog, epilog, name, id}; the
 * prefix and ctor initializer are only needed to emit the linker-facing REL
 * symbols. A row therefore cannot acquire a path, binding, or report-name
 * mismatch by being edited in only one of those three places. */
extern void mp6_mdmini_reset(void);
extern void mp6_micquizmyoko_reset(void);
extern void mp6_micquizishi_reset(void);
extern void mp6_micquizohde_reset(void);
extern void mp6_m605_reset(void);
extern void mp6_m605_unload(void);
extern void mp6_m610_reset(void);
extern void mp6_m610_unload(void);
extern void mp6_m611_reset(void);
extern void mp6_m611_unload(void);
extern void mp6_m623_reset(void);
extern void mp6_m623_unload(void);
extern void mp6_m628_reset(void);
extern void mp6_m628_unload(void);
extern void mp6_m634_reset(void);
extern void mp6_m634_unload(void);
extern void mp6_m648_reset(void);
extern void mp6_m648_unload(void);
extern void mp6_m672_reset(void);
extern void mp6_m672_unload(void);
extern void mp6_m603_reset(void);
extern void mp6_m603_unload(void);
extern void mp6_m681_reset(void);
extern void mp6_m681_unload(void);
extern void mp6_m652_reset(void);
extern void mp6_m652_unload(void);
extern void mp6_m622_reset(void);
extern void mp6_m622_unload(void);
extern void mp6_m654_reset(void);
extern void mp6_m654_unload(void);
extern void mp6_m604_reset(void);
extern void mp6_m604_unload(void);
extern void mp6_m624_reset(void);
extern void mp6_m624_unload(void);
extern void mp6_m639_reset(void);
extern void mp6_m639_unload(void);
extern void mp6_m653_reset(void);
extern void mp6_m653_unload(void);
extern void mp6_m655_reset(void);
extern void mp6_m655_unload(void);
extern void mp6_m671_reset(void);
extern void mp6_m671_unload(void);
extern void mp6_m673_reset(void);
extern void mp6_m673_unload(void);
extern void mp6_m677_reset(void);
extern void mp6_m677_unload(void);

/* The engine tears down heaps before the REL epilog. C++ owners and static
 * containers must be destroyed while their game resources still exist. */
void mp6_dll_cpp_teardown(void)
{
    mp6_m605_unload();
    mp6_m610_unload();
    mp6_m611_unload();
    mp6_m623_unload();
    mp6_m628_unload();
    mp6_m634_unload();
    mp6_m648_unload();
    mp6_m672_unload();
    mp6_m603_unload();
    mp6_m681_unload();
    mp6_m652_unload();
    mp6_m622_unload();
    mp6_m654_unload();
    mp6_m604_unload();
    mp6_m624_unload();
    mp6_m639_unload();
    mp6_m653_unload();
    mp6_m655_unload();
    mp6_m671_unload();
    mp6_m673_unload();
    mp6_m677_unload();
}
extern void mp6_m629_reset(void);
extern void mp6_m627_reset(void);
extern void mp6_m664_reset(void);
extern void mp6_m658_reset(void);
extern void mp6_m636_reset(void);
extern void mp6_m643_reset(void);
extern void mp6_m649_reset(void);
extern void mp6_m667_reset(void);
extern void mp6_m646_reset(void);
extern void mp6_m675_reset(void);
extern void mp6_mgmrensho_reset(void);
extern void mp6_m662_reset(void);
extern void mp6_m631_reset(void);
extern void mp6_m625_reset(void);
extern void mp6_m644_reset(void);
extern void mp6_m680_reset(void);
extern void mp6_m609_reset(void);
extern void mp6_m619_reset(void);
extern void mp6_m647_reset(void);
extern void mp6_m660_reset(void);
extern void mp6_m617_reset(void);
extern void mp6_m620_reset(void);
extern void mp6_m642_reset(void);
extern void mp6_m665_reset(void);
extern void mp6_m666_reset(void);
extern void mp6_m699_reset(void);
extern void mp6_m679_reset(void);
extern void mp6_m678_reset(void);
extern void mp6_m669_reset(void);
extern void mp6_m663_reset(void);
extern void mp6_m661_reset(void);
extern void mp6_m645_reset(void);
extern void mp6_m641_reset(void);
extern void mp6_m615_reset(void);
extern void mp6_m614_reset(void);
extern void mp6_m607_reset(void);
extern void mp6_m606_reset(void);
extern void mp6_m601_reset(void);
extern void mp6_m613_reset(void);
extern void mp6_m626_reset(void);
extern void mp6_m674_reset(void);
extern void mp6_m676_reset(void);
extern void mp6_mgmtournament_reset(void);
extern void mp6_ttwars_reset(void);
extern void mp6_w03_reset(void);
extern void mp6_w04_reset(void);
extern void mp6_m616_reset(void);
extern void mp6_m670_reset(void);
extern void mp6_m602_reset(void);
extern void mp6_m608_reset(void);
extern void mp6_m612_reset(void);
extern void mp6_m618_reset(void);
extern void mp6_m621_reset(void);
extern void mp6_m630_reset(void);
extern void mp6_m632_reset(void);
extern void mp6_m635_reset(void);
extern void mp6_m637_reset(void);
extern void mp6_m638_reset(void);
extern void mp6_m640_reset(void);
extern void mp6_m650_reset(void);
extern void mp6_m651_reset(void);
extern void mp6_m656_reset(void);
extern void mp6_m657_reset(void);
extern void mp6_m633_reset(void);
extern void mp6_m659_reset(void);
extern void mp6_m668_reset(void);
extern void mp6_mikeact_reset(void);
#define MP6_M616_CTORS { mp6_m616_reset, 0 }
#define MP6_M670_CTORS { mp6_m670_reset, 0 }
extern void mp6_inst_reset(void);
extern void mp6_mgmfree_reset(void);
#define MP6_INST_CTORS { mp6_inst_reset, 0 }
#define MP6_MGMFREE_CTORS { mp6_mgmfree_reset, 0 }
#define MP6_M602_CTORS { mp6_m602_reset, 0 }
#define MP6_M608_CTORS { mp6_m608_reset, 0 }
#define MP6_M612_CTORS { mp6_m612_reset, 0 }
#define MP6_M618_CTORS { mp6_m618_reset, 0 }
#define MP6_M621_CTORS { mp6_m621_reset, 0 }
#define MP6_M630_CTORS { mp6_m630_reset, 0 }
#define MP6_M632_CTORS { mp6_m632_reset, 0 }
#define MP6_M635_CTORS { mp6_m635_reset, 0 }
#define MP6_M637_CTORS { mp6_m637_reset, 0 }
#define MP6_M638_CTORS { mp6_m638_reset, 0 }
#define MP6_M640_CTORS { mp6_m640_reset, 0 }
#define MP6_M650_CTORS { mp6_m650_reset, 0 }
#define MP6_M651_CTORS { mp6_m651_reset, 0 }
#define MP6_M656_CTORS { mp6_m656_reset, 0 }
#define MP6_M657_CTORS { mp6_m657_reset, 0 }
#define MP6_M633_CTORS { mp6_m633_reset, 0 }
#define MP6_M659_CTORS { mp6_m659_reset, 0 }
#define MP6_M668_CTORS { mp6_m668_reset, 0 }
#define MP6_MD_MINI_CTORS { mp6_mdmini_reset, 0 }
#define MP6_M629_CTORS { mp6_m629_reset, 0 }
#define MP6_M627_CTORS { mp6_m627_reset, 0 }
#define MP6_M664_CTORS { mp6_m664_reset, 0 }
#define MP6_M658_CTORS { mp6_m658_reset, 0 }
#define MP6_M636_CTORS { mp6_m636_reset, 0 }
#define MP6_M643_CTORS { mp6_m643_reset, 0 }
#define MP6_M649_CTORS { mp6_m649_reset, 0 }
#define MP6_M667_CTORS { mp6_m667_reset, 0 }
#define MP6_M646_CTORS { mp6_m646_reset, 0 }
#define MP6_M675_CTORS { mp6_m675_reset, 0 }
#define MP6_MGMRENSHO_CTORS { mp6_mgmrensho_reset, 0 }
#define MP6_M662_CTORS { mp6_m662_reset, 0 }
#define MP6_M631_CTORS { mp6_m631_reset, 0 }
#define MP6_M625_CTORS { mp6_m625_reset, 0 }
#define MP6_M644_CTORS { mp6_m644_reset, 0 }
#define MP6_M680_CTORS { mp6_m680_reset, 0 }
#define MP6_M609_CTORS { mp6_m609_reset, 0 }
#define MP6_M619_CTORS { mp6_m619_reset, 0 }
#define MP6_M647_CTORS { mp6_m647_reset, 0 }
#define MP6_M660_CTORS { mp6_m660_reset, 0 }
#define MP6_M617_CTORS { mp6_m617_reset, 0 }
#define MP6_M620_CTORS { mp6_m620_reset, 0 }
#define MP6_M642_CTORS { mp6_m642_reset, 0 }
#define MP6_M665_CTORS { mp6_m665_reset, 0 }
#define MP6_M666_CTORS { mp6_m666_reset, 0 }
#define MP6_M699_CTORS { mp6_m699_reset, 0 }
#define MP6_M679_CTORS { mp6_m679_reset, 0 }
#define MP6_M678_CTORS { mp6_m678_reset, 0 }
#define MP6_M669_CTORS { mp6_m669_reset, 0 }
#define MP6_M663_CTORS { mp6_m663_reset, 0 }
#define MP6_M661_CTORS { mp6_m661_reset, 0 }
#define MP6_M645_CTORS { mp6_m645_reset, 0 }
#define MP6_M641_CTORS { mp6_m641_reset, 0 }
#define MP6_M615_CTORS { mp6_m615_reset, 0 }
#define MP6_M614_CTORS { mp6_m614_reset, 0 }
#define MP6_M607_CTORS { mp6_m607_reset, 0 }
#define MP6_M606_CTORS { mp6_m606_reset, 0 }
#define MP6_M601_CTORS { mp6_m601_reset, 0 }
#define MP6_M613_CTORS { mp6_m613_reset, 0 }
#define MP6_M626_CTORS { mp6_m626_reset, 0 }
#define MP6_M674_CTORS { mp6_m674_reset, 0 }
#define MP6_M676_CTORS { mp6_m676_reset, 0 }
#define MP6_MGMTOURNAMENT_CTORS { mp6_mgmtournament_reset, 0 }
#define MP6_TTWARS_CTORS { mp6_ttwars_reset, 0 }
#define MP6_W03_CTORS { mp6_w03_reset, 0 }
#define MP6_W04_CTORS { mp6_w04_reset, 0 }
#define MP6_OWNER_CTORS(prefix) { mp6_##prefix##_reset, 0 }
#define MP6_COVERAGE_DLLS(X) \
    X(mdmic, "dll/mdmicdll.rel", mdmic_prolog, mdmic_epilog, "mdmicdll", MDMIC, MP6_OWNER_CTORS(mdmic)) \
    X(mdbank, "dll/mdbankdll.rel", mdbank_prolog, mdbank_epilog, "mdbankdll", MDBANK, MP6_OWNER_CTORS(mdbank)) \
    X(mdsing, "dll/mdsingdll.rel", mdsing_prolog, mdsing_epilog, "mdsingdll", MDSING, MP6_OWNER_CTORS(mdsing)) \
    X(mgmbattle, "dll/mgmbattledll.rel", mgmbattle_prolog, mgmbattle_epilog, "mgmbattledll", MGMBATTLE, MP6_OWNER_CTORS(mgmbattle)) \
    X(mgmbingo, "dll/mgmbingodll.rel", mgmbingo_prolog, mgmbingo_epilog, "mgmbingodll", MGMBINGO, MP6_OWNER_CTORS(mgmbingo)) \
    X(mgmdecathlon, "dll/mgmdecathlondll.rel", mgmdecathlon_prolog, mgmdecathlon_epilog, "mgmdecathlondll", MGMDECATHLON, MP6_OWNER_CTORS(mgmdecathlon)) \
    X(w02, "dll/w02dll.rel", w02_prolog, w02_epilog, "w02dll", W02, MP6_OWNER_CTORS(w02)) \
    X(w05, "dll/w05dll.rel", w05_prolog, w05_epilog, "w05dll", W05, MP6_OWNER_CTORS(w05)) \
    X(w06, "dll/w06dll.rel", w06_prolog, w06_epilog, "w06dll", W06, MP6_OWNER_CTORS(w06)) \
    X(w10, "dll/w10dll.rel", w10_prolog, w10_epilog, "w10dll", W10, MP6_OWNER_CTORS(w10)) \
    X(w11, "dll/w11dll.rel", w11_prolog, w11_epilog, "w11dll", W11, MP6_OWNER_CTORS(w11)) \
    X(s01, "dll/s01dll.rel", s01_prolog, s01_epilog, "s01dll", S01, MP6_OWNER_CTORS(s01)) \
    X(s02, "dll/s02dll.rel", s02_prolog, s02_epilog, "s02dll", S02, MP6_OWNER_CTORS(s02)) \
    X(s03, "dll/s03dll.rel", s03_prolog, s03_epilog, "s03dll", S03, MP6_OWNER_CTORS(s03)) \
    X(actman, "dll/actmandll.rel", actman_prolog, actman_epilog, "actmandll", ACTMAN, MP6_OWNER_CTORS(actman)) \
    X(ending, "dll/endingdll.rel", ending_prolog, ending_epilog, "endingdll", ENDING, MP6_OWNER_CTORS(ending)) \
    X(meschk, "dll/meschkdll.rel", meschk_prolog, meschk_epilog, "meschkdll", MESCHK, MP6_OWNER_CTORS(meschk)) \
    X(micquiz, "dll/micquizdll.rel", micquiz_prolog, micquiz_epilog, "micquizdll", MICQUIZ, MP6_OWNER_CTORS(micquiz)) \
    X(micquizsel, "dll/micquizseldll.rel", micquizsel_prolog, micquizsel_epilog, "micquizseldll", MICQUIZSEL, MP6_OWNER_CTORS(micquizsel)) \
    X(micquizishi, "dll/micquizishidll.rel", micquizishi_prolog, micquizishi_epilog, "micquizishidll", MICQUIZISHI, MP6_OWNER_CTORS(micquizishi)) \
    X(micquizohde, "dll/micquizohdedll.rel", micquizohde_prolog, micquizohde_epilog, "micquizohdedll", MICQUIZOHDE, MP6_OWNER_CTORS(micquizohde)) \
    X(miraclebook, "dll/miraclebookdll.rel", miraclebook_prolog, miraclebook_epilog, "miraclebookdll", MIRACLEBOOK, MP6_OWNER_CTORS(miraclebook)) \
    X(motchk, "dll/motchkdll.rel", motchk_prolog, motchk_epilog, "motchkdll", MOTCHK, MP6_OWNER_CTORS(motchk)) \
    X(opening, "dll/openingdll.rel", opening_prolog, opening_epilog, "openingdll", OPENING, MP6_OWNER_CTORS(opening)) \
    X(option, "dll/optiondll.rel", option_prolog, option_epilog, "optiondll", OPTION, MP6_OWNER_CTORS(option)) \
    X(result, "dll/resultdll.rel", result_prolog, result_epilog, "resultdll", RESULT, MP6_OWNER_CTORS(result)) \
    X(saf, "dll/safdll.rel", saf_prolog, saf_epilog, "safdll", SAF, MP6_OWNER_CTORS(saf)) \
    X(sequence, "dll/sequencedll.rel", sequence_prolog, sequence_epilog, "sequencedll", SEQUENCE, MP6_OWNER_CTORS(sequence)) \
    X(staff, "dll/staffdll.rel", staff_prolog, staff_epilog, "staffdll", STAFF, MP6_OWNER_CTORS(staff))
#define MP6_DECLARE_COVERAGE_RESET(prefix, path, prolog, epilog, name, id, ctor_init) \
    extern void mp6_##prefix##_reset(void);
MP6_COVERAGE_DLLS(MP6_DECLARE_COVERAGE_RESET)
#undef MP6_DECLARE_COVERAGE_RESET

#define MP6_RECOVERED_DLLS(X) \
    X(m648, "dll/m648dll.rel", m648_prolog, m648_epilog, "m648dll", M648, MP6_OWNER_CTORS(m648)) \
    X(m672, "dll/m672dll.rel", m672_prolog, m672_epilog, "m672dll", M672, MP6_OWNER_CTORS(m672)) \
    X(m603, "dll/m603dll.rel", m603_prolog, m603_epilog, "m603dll", M603, MP6_OWNER_CTORS(m603)) \
    X(m681, "dll/m681dll.rel", m681_prolog, m681_epilog, "m681dll", M681, MP6_OWNER_CTORS(m681)) \
    X(m652, "dll/m652dll.rel", m652_prolog, m652_epilog, "m652dll", M652, MP6_OWNER_CTORS(m652)) \
    X(m654, "dll/m654dll.rel", m654_prolog, m654_epilog, "m654dll", M654, MP6_OWNER_CTORS(m654)) \
    X(m604, "dll/m604dll.rel", m604_prolog, m604_epilog, "m604dll", M604, MP6_OWNER_CTORS(m604)) \
    X(m624, "dll/m624dll.rel", m624_prolog, m624_epilog, "m624dll", M624, MP6_OWNER_CTORS(m624)) \
    X(m639, "dll/m639dll.rel", m639_prolog, m639_epilog, "m639dll", M639, MP6_OWNER_CTORS(m639)) \
    X(m653, "dll/m653dll.rel", m653_prolog, m653_epilog, "m653dll", M653, MP6_OWNER_CTORS(m653)) \
    X(m655, "dll/m655dll.rel", m655_prolog, m655_epilog, "m655dll", M655, MP6_OWNER_CTORS(m655)) \
    X(m671, "dll/m671dll.rel", m671_prolog, m671_epilog, "m671dll", M671, MP6_OWNER_CTORS(m671)) \
    X(m673, "dll/m673dll.rel", m673_prolog, m673_epilog, "m673dll", M673, MP6_OWNER_CTORS(m673)) \
    X(m677, "dll/m677dll.rel", m677_prolog, m677_epilog, "m677dll", M677, MP6_OWNER_CTORS(m677)) \
    X(m622, "dll/m622dll.rel", m622_prolog, m622_epilog, "m622dll", M622, MP6_OWNER_CTORS(m622)) \
    X(mikeact, "dll/mikeactdll.rel", mikeact_prolog, mikeact_epilog, "mikeactdll", MIKEACT, MP6_OWNER_CTORS(mikeact)) \
    X(micquizmyoko, "dll/micquizmyokodll.rel", micquizmyoko_prolog, micquizmyoko_epilog, "micquizmyokodll", MICQUIZMYOKO, MP6_OWNER_CTORS(micquizmyoko)) \
    X(m699, "dll/m699dll.rel", m699_prolog, m699_epilog, "m699dll", M699, MP6_M699_CTORS) \
    X(m679, "dll/m679dll.rel", m679_prolog, m679_epilog, "m679dll", M679, MP6_M679_CTORS) \
    X(m678, "dll/m678dll.rel", m678_prolog, m678_epilog, "m678dll", M678, MP6_M678_CTORS) \
    X(m669, "dll/m669dll.rel", m669_prolog, m669_epilog, "m669dll", M669, MP6_M669_CTORS) \
    X(m663, "dll/m663dll.rel", m663_prolog, m663_epilog, "m663dll", M663, MP6_M663_CTORS) \
    X(m661, "dll/m661dll.rel", m661_prolog, m661_epilog, "m661dll", M661, MP6_M661_CTORS) \
    X(m645, "dll/m645dll.rel", m645_prolog, m645_epilog, "m645dll", M645, MP6_M645_CTORS) \
    X(m641, "dll/m641dll.rel", m641_prolog, m641_epilog, "m641dll", M641, MP6_M641_CTORS) \
    X(m615, "dll/m615dll.rel", m615_prolog, m615_epilog, "m615dll", M615, MP6_M615_CTORS) \
    X(m614, "dll/m614dll.rel", m614_prolog, m614_epilog, "m614dll", M614, MP6_M614_CTORS) \
    X(m607, "dll/m607dll.rel", m607_prolog, m607_epilog, "m607dll", M607, MP6_M607_CTORS) \
    X(m606, "dll/m606dll.rel", m606_prolog, m606_epilog, "m606dll", M606, MP6_M606_CTORS) \
    X(m601, "dll/m601dll.rel", m601_prolog, m601_epilog, "m601dll", M601, MP6_M601_CTORS) \
    X(w04, "dll/w04dll.rel", w04_prolog, w04_epilog, "w04dll", W04, MP6_W04_CTORS) \
    X(w03, "dll/w03dll.rel", w03_prolog, w03_epilog, "w03dll", W03, MP6_W03_CTORS) \
    X(ttwars, "dll/ttwarsdll.rel", ttwars_prolog, ttwars_epilog, "ttwarsdll", TTWARS, MP6_TTWARS_CTORS) \
    X(m616Dll, "dll/m616dll.rel", m616Dll_prolog, m616Dll_epilog, "m616Dll", M616, MP6_M616_CTORS) \
    X(m670Dll, "dll/m670dll.rel", m670Dll_prolog, m670Dll_epilog, "m670Dll", M670, MP6_M670_CTORS) \
    X(m602, "dll/m602dll.rel", m602_prolog, m602_epilog, "m602dll", M602, MP6_M602_CTORS) \
    X(m608, "dll/m608dll.rel", m608_prolog, m608_epilog, "m608dll", M608, MP6_M608_CTORS) \
    X(m612, "dll/m612dll.rel", m612_prolog, m612_epilog, "m612dll", M612, MP6_M612_CTORS) \
    X(m618, "dll/m618dll.rel", m618_prolog, m618_epilog, "m618dll", M618, MP6_M618_CTORS) \
    X(m621, "dll/m621dll.rel", m621_prolog, m621_epilog, "m621dll", M621, MP6_M621_CTORS) \
    X(m627, "dll/m627dll.rel", m627_prolog, m627_epilog, "m627dll", M627, MP6_M627_CTORS) \
    X(m629, "dll/m629dll.rel", m629_prolog, m629_epilog, "m629dll", M629, MP6_M629_CTORS) \
    X(m630, "dll/m630dll.rel", m630_prolog, m630_epilog, "m630dll", M630, MP6_M630_CTORS) \
    X(m631, "dll/m631dll.rel", m631_prolog, m631_epilog, "m631dll", M631, MP6_M631_CTORS) \
    X(m632, "dll/m632dll.rel", m632_prolog, m632_epilog, "m632dll", M632, MP6_M632_CTORS) \
    X(m635, "dll/m635dll.rel", m635_prolog, m635_epilog, "m635dll", M635, MP6_M635_CTORS) \
    X(m636, "dll/m636dll.rel", m636_prolog, m636_epilog, "m636dll", M636, MP6_M636_CTORS) \
    X(m637, "dll/m637dll.rel", m637_prolog, m637_epilog, "m637dll", M637, MP6_M637_CTORS) \
    X(m638, "dll/m638dll.rel", m638_prolog, m638_epilog, "m638dll", M638, MP6_M638_CTORS) \
    X(m640, "dll/m640dll.rel", m640_prolog, m640_epilog, "m640dll", M640, MP6_M640_CTORS) \
    X(m650, "dll/m650dll.rel", m650_prolog, m650_epilog, "m650dll", M650, MP6_M650_CTORS) \
    X(m651, "dll/m651dll.rel", m651_prolog, m651_epilog, "m651dll", M651, MP6_M651_CTORS) \
    X(m656, "dll/m656dll.rel", m656_prolog, m656_epilog, "m656dll", M656, MP6_M656_CTORS) \
    X(m657, "dll/m657dll.rel", m657_prolog, m657_epilog, "m657dll", M657, MP6_M657_CTORS) \
    X(m633, "dll/m633dll.rel", m633_prolog, m633_epilog, "m633dll", M633, MP6_M633_CTORS) \
    X(m659, "dll/m659dll.rel", m659_prolog, m659_epilog, "m659dll", M659, MP6_M659_CTORS) \
    X(m643, "dll/m643dll.rel", m643_prolog, m643_epilog, "m643dll", M643, MP6_M643_CTORS) \
    X(m646, "dll/m646dll.rel", m646_prolog, m646_epilog, "m646dll", M646, MP6_M646_CTORS) \
    X(m649, "dll/m649dll.rel", m649_prolog, m649_epilog, "m649dll", M649, MP6_M649_CTORS) \
    X(m658, "dll/m658dll.rel", m658_prolog, m658_epilog, "m658dll", M658, MP6_M658_CTORS) \
    X(m664, "dll/m664dll.rel", m664_prolog, m664_epilog, "m664dll", M664, MP6_M664_CTORS) \
    X(m667, "dll/m667dll.rel", m667_prolog, m667_epilog, "m667dll", M667, MP6_M667_CTORS) \
    X(m668, "dll/m668dll.rel", m668_prolog, m668_epilog, "m668dll", M668, MP6_M668_CTORS) \
    X(m675, "dll/m675dll.rel", m675_prolog, m675_epilog, "m675dll", M675, MP6_M675_CTORS) \
    X(m662, "dll/m662dll.rel", m662_prolog, m662_epilog, "m662dll", M662, MP6_M662_CTORS) \
    X(m625, "dll/m625dll.rel", m625_prolog, m625_epilog, "m625dll", M625, MP6_M625_CTORS) \
    X(m644, "dll/m644dll.rel", m644_prolog, m644_epilog, "m644dll", M644, MP6_M644_CTORS) \
    X(m680, "dll/m680dll.rel", m680_prolog, m680_epilog, "m680dll", M680, MP6_M680_CTORS) \
    X(m613, "dll/m613dll.rel", m613_prolog, m613_epilog, "m613dll", M613, MP6_M613_CTORS) \
    X(m626, "dll/m626dll.rel", m626_prolog, m626_epilog, "m626dll", M626, MP6_M626_CTORS) \
    X(m674, "dll/m674dll.rel", m674_prolog, m674_epilog, "m674dll", M674, MP6_M674_CTORS) \
    X(m676, "dll/m676dll.rel", m676_prolog, m676_epilog, "m676dll", M676, MP6_M676_CTORS) \
    X(m609, "dll/m609dll.rel", m609_prolog, m609_epilog, "m609dll", M609, MP6_M609_CTORS) \
    X(m619, "dll/m619dll.rel", m619_prolog, m619_epilog, "m619dll", M619, MP6_M619_CTORS) \
    X(m647, "dll/m647dll.rel", m647_prolog, m647_epilog, "m647dll", M647, MP6_M647_CTORS) \
    X(m660, "dll/m660dll.rel", m660_prolog, m660_epilog, "m660dll", M660, MP6_M660_CTORS) \
    X(m617, "dll/m617dll.rel", m617_prolog, m617_epilog, "m617dll", M617, MP6_M617_CTORS) \
    X(m620, "dll/m620dll.rel", m620_prolog, m620_epilog, "m620dll", M620, MP6_M620_CTORS) \
    X(m642, "dll/m642dll.rel", m642_prolog, m642_epilog, "m642dll", M642, MP6_M642_CTORS) \
    X(m665, "dll/m665dll.rel", m665_prolog, m665_epilog, "m665dll", M665, MP6_M665_CTORS) \
    X(m666, "dll/m666dll.rel", m666_prolog, m666_epilog, "m666dll", M666, MP6_M666_CTORS) \
    X(mdmini, "dll/mdminidll.rel", mdmini_prolog, mdmini_epilog, "mdminidll", MDMINI, MP6_MD_MINI_CTORS) \
    X(mgmfree, "dll/mgmfreedll.rel", mgmfree_prolog, mgmfree_epilog, "mgmfreedll", MGMFREE, MP6_MGMFREE_CTORS) \
    X(mgmrensho, "dll/mgmrenshodll.rel", mgmrensho_prolog, mgmrensho_epilog, "mgmrenshodll", MGMRENSHO, MP6_MGMRENSHO_CTORS) \
    X(mgmtournament, "dll/mgmtournamentdll.rel", mgmtournament_prolog, mgmtournament_epilog, "mgmtournamentdll", MGMTOURNAMENT, MP6_MGMTOURNAMENT_CTORS) \
    X(inst, "dll/instdll.rel", inst_prolog, inst_epilog, "instdll", INST, MP6_INST_CTORS) \
    MP6_COVERAGE_DLLS(X) \
    X(m605, "dll/m605dll.rel", m605_prolog, m605_epilog, "m605dll", M605, MP6_OWNER_CTORS(m605)) \
    X(m610, "dll/m610dll.rel", m610_prolog, m610_epilog, "m610dll", M610, MP6_OWNER_CTORS(m610)) \
    X(m611, "dll/m611dll.rel", m611_prolog, m611_epilog, "m611dll", M611, MP6_OWNER_CTORS(m611)) \
    X(m623, "dll/m623dll.rel", m623_prolog, m623_epilog, "m623dll", M623, MP6_OWNER_CTORS(m623)) \
    X(m628, "dll/m628dll.rel", m628_prolog, m628_epilog, "m628dll", M628, MP6_OWNER_CTORS(m628)) \
    X(m634, "dll/m634dll.rel", m634_prolog, m634_epilog, "m634dll", M634, MP6_OWNER_CTORS(m634))

#define MP6_ENUM_RECOVERED_DLL(prefix, path, prolog, epilog, name, id, ctor_init) MP6_DLL_##id,
enum {
    MP6_DLL_NONE = 0,
    MP6_DLL_BOOT,
    MP6_DLL_SELMENU,
    MP6_DLL_FILESEL,
    MP6_DLL_MDSEL,
    MP6_DLL_MDPARTY,
    MP6_DLL_W01,
    MP6_DLL_MDPRESULT,
    MP6_RECOVERED_DLLS(MP6_ENUM_RECOVERED_DLL)
};
#undef MP6_ENUM_RECOVERED_DLL

#define MP6_DECLARE_RECOVERED_DLL(prefix, path, prolog, epilog, name, id, ctor_init) \
    extern int prolog(void); \
    extern void epilog(void); \
    const VoidFunc prefix##_ctors[] = ctor_init; \
    const VoidFunc prefix##_dtors[] = { 0 };
MP6_RECOVERED_DLLS(MP6_DECLARE_RECOVERED_DLL)
#undef MP6_DECLARE_RECOVERED_DLL

typedef struct {
    const char *path;
    int (*prolog)(void);
    void (*epilog)(void);
    const char *name;
    int id;
} Mp6RecoveredDll;

#define MP6_RECOVERED_DLL_ROW(prefix, path, prolog, epilog, name, id, ctor_init) \
    { path, &prolog, &epilog, name, MP6_DLL_##id },
static const Mp6RecoveredDll g_recoveredDlls[] = {
    MP6_RECOVERED_DLLS(MP6_RECOVERED_DLL_ROW)
};
#undef MP6_RECOVERED_DLL_ROW

static int mp6_dll_name_equal(const char *left, const char *right)
{
    while (*left && *right &&
           tolower((unsigned char)*left) == tolower((unsigned char)*right)) {
        ++left;
        ++right;
    }
    return *left == 0 && *right == 0;
}

static const Mp6RecoveredDll *mp6_recovered_dll_by_path(const char *path)
{
    size_t i;
    for (i = 0; i < sizeof(g_recoveredDlls) / sizeof(g_recoveredDlls[0]); i++) {
        if (mp6_dll_name_equal(path, g_recoveredDlls[i].path)) {
            return &g_recoveredDlls[i];
        }
    }
    return NULL;
}

static const Mp6RecoveredDll *mp6_recovered_dll_by_id(unsigned id)
{
    size_t i;
    for (i = 0; i < sizeof(g_recoveredDlls) / sizeof(g_recoveredDlls[0]); i++) {
        if ((unsigned)g_recoveredDlls[i].id == id) {
            return &g_recoveredDlls[i];
        }
    }
    return NULL;
}


/* Side table: DVDOpen tags a DVDFileInfo* with which synthetic DLL it is;
 * DVDReadAsyncPrio/DVDReadPrio/DVDClose consult it by pointer identity.
 * (DVDFileInfo has no spare field we can safely repurpose without risking
 * a real field game/dvd.c also reads, so a small side table is cleaner.) */
#define MP6_MAX_OPEN_SYNTH 8
static struct { DVDFileInfo *key; int dll; } g_openSynth[MP6_MAX_OPEN_SYNTH];

static int synth_dll_for_path(const char *path)
{
    if (strcmp(path, "dll/bootdll.rel") == 0) return MP6_DLL_BOOT;
    if (strcmp(path, "dll/selmenuDLL.rel") == 0) return MP6_DLL_SELMENU;
    if (strcmp(path, "dll/fileseldll.rel") == 0) return MP6_DLL_FILESEL;
    /* Exact path string per game/ovllist.c's own `DLL(name)` macro
     * expansion, `{ "dll/" #name ".rel", 0 }` of ovl_table.h's
     * DLL(mdseldll) entry -- all lowercase, unlike selmenuDLL above. */
    if (strcmp(path, "dll/mdseldll.rel") == 0) return MP6_DLL_MDSEL;
    /* Same DLL(name) macro expansion, ovl_table.h line 92 =
     * DLL(mdpartydll) = index 91 -- all lowercase again. */
    if (strcmp(path, "dll/mdpartydll.rel") == 0) return MP6_DLL_MDPARTY;
    if (strcmp(path, "dll/mdpresultdll.rel") == 0) return MP6_DLL_MDPRESULT;
    /* ovl_table.h's DLL(w01dll) expansion is exactly this lowercase path. */
    if (strcmp(path, "dll/w01dll.rel") == 0) return MP6_DLL_W01;
    {
        const Mp6RecoveredDll *recovered = mp6_recovered_dll_by_path(path);
        if (recovered != NULL) {
            return recovered->id;
        }
    }
    return MP6_DLL_NONE;
}

static void synth_tag(DVDFileInfo *f, int dll)
{
    int i;
    for (i = 0; i < MP6_MAX_OPEN_SYNTH; i++) {
        if (g_openSynth[i].key == NULL || g_openSynth[i].key == f) {
            g_openSynth[i].key = f;
            g_openSynth[i].dll = dll;
            return;
        }
    }
    fprintf(stderr, "[WARN] dll_bridge: synth-file table full, dropping tag for %p\n", (void *)f);
}

static int synth_lookup(DVDFileInfo *f)
{
    int i;
    for (i = 0; i < MP6_MAX_OPEN_SYNTH; i++) {
        if (g_openSynth[i].key == f) return g_openSynth[i].dll;
    }
    return MP6_DLL_NONE;
}

static void synth_untag(DVDFileInfo *f)
{
    int i;
    for (i = 0; i < MP6_MAX_OPEN_SYNTH; i++) {
        if (g_openSynth[i].key == f) {
            g_openSynth[i].key = NULL;
            g_openSynth[i].dll = MP6_DLL_NONE;
            return;
        }
    }
}

BOOL DVDOpen(char *fileName, DVDFileInfo *fileInfo)
{
    MP6_LOG_ONCE("DVD", "DVDOpen");
    memset(fileInfo, 0, sizeof(*fileInfo));
    {
        int dll = synth_dll_for_path(fileName);
        if (dll != MP6_DLL_NONE) {
            fileInfo->length = sizeof(OSModuleHeader);
            synth_tag(fileInfo, dll);
            return TRUE;
        }
    }
    /* Real disc file, served over the extracted GP6E01/files/ tree -- see
     * src/dvd/dvd_files.c. Honestly returns FALSE ("not found") if
     * fileName isn't a real FST entry, or is one but the extracted file
     * is missing. */
    if (mp6_dvd_open_by_path(fileName, fileInfo)) {
        return TRUE;
    }
    printf("[BOOT] DVDOpen: \"%s\" not found (not a synthetic REL path, not a real FST entry)\n", fileName);
    return FALSE;
}

static void fill_fake_module_header(void *addr, s32 length, int dll)
{
    OSModuleHeader *hdr = (OSModuleHeader *)addr;
    if ((size_t)length < sizeof(OSModuleHeader)) {
        memset(addr, 0, (size_t)length);
        return;
    }
    memset(hdr, 0, sizeof(*hdr));
    hdr->info.id = (OSModuleID)(0xD11C0000u + (unsigned)dll);
    /* Everything else (numSections, bssSize, prolog/epilog offsets, ...)
     * stays 0 -- OSLink() below never walks sections, it just recognizes
     * info.id and writes the real function pointers directly. */
}

BOOL DVDReadAsyncPrio(DVDFileInfo *fileInfo, void *addr, s32 length, s32 offset, DVDCallback callback, s32 prio)
{
    MP6_LOG_ONCE("DVD", "DVDReadAsyncPrio");
    (void)prio;
    {
        int dll = synth_lookup(fileInfo);
        if (dll != MP6_DLL_NONE) {
            (void)offset;
            fill_fake_module_header(addr, length, dll);
            if (callback) callback(length, fileInfo);
            return TRUE;
        }
    }
    /* Real file, completes synchronously (see src/dvd/dvd_files.c's
     * header comment for why every reachable caller in this slice
     * tolerates that) -- the callback has already fired and `addr`
     * already holds the bytes by the time this returns. */
    if (mp6_dvd_read(fileInfo, addr, length, offset)) {
        if (callback) callback(length, fileInfo);
        return TRUE;
    }
    if (callback) callback(DVD_RESULT_FATAL_ERROR, fileInfo);
    return FALSE;
}

BOOL DVDReadPrio(DVDFileInfo *fileInfo, void *addr, s32 length, s32 offset, s32 prio)
{
    MP6_LOG_ONCE("DVD", "DVDReadPrio");
    (void)prio;
    {
        int dll = synth_lookup(fileInfo);
        if (dll != MP6_DLL_NONE) {
            (void)offset;
            fill_fake_module_header(addr, length, dll);
            return TRUE;
        }
    }
    return mp6_dvd_read(fileInfo, addr, length, offset);
}

BOOL DVDClose(DVDFileInfo *f)
{
    MP6_LOG_ONCE("DVD", "DVDClose");
    synth_untag(f);
    mp6_dvd_close(f); /* no-op if f isn't one of ITS open handles */
    return TRUE;
}

s32 DVDGetDriveStatus(void)
{
    MP6_LOG_ONCE("DVD", "DVDGetDriveStatus");
    /* A constant, never-changing "fine" status so game/dvd.c's
     * HuDvdErrorWatch() (which only acts on a CHANGE in status) never
     * fires any of its error branches. See this file's header comment. */
    return 0;
}

BOOL DVDFastOpen(s32 entrynum, DVDFileInfo *fileInfo)
{
    MP6_LOG_ONCE("DVD", "DVDFastOpen");
    memset(fileInfo, 0, sizeof(*fileInfo));
    /* Entrynum-only open (no path string) -- there's no synthetic-REL
     * path here at all (the fake DLLs are only ever opened by literal
     * path string, see DVDOpen above), so this is entirely real-FST
     * territory. entrynum comes from a prior real
     * DVDConvertPathToEntrynum() call the caller cached (e.g. game/data.c's
     * HuDataInit() populates DataDirStat[].entryNum this way). */
    return mp6_dvd_open_by_entrynum(entrynum, fileInfo);
}

s32 DVDCancel(volatile DVDCommandBlock *block)
{
    MP6_LOG_ONCE("DVD", "DVDCancel");
    (void)block;
    return 0;
}

BOOL DVDCancelAsync(DVDCommandBlock *block, DVDCBCallback callback)
{
    MP6_LOG_ONCE("DVD", "DVDCancelAsync");
    (void)block;
    (void)callback;
    return TRUE;
}

s32 DVDGetCommandBlockStatus(const DVDCommandBlock *block)
{
    MP6_LOG_ONCE("DVD", "DVDGetCommandBlockStatus");
    (void)block;
    return 0;
}

s32 DVDConvertPathToEntrynum(char *pathPtr)
{
    /* HuDataInit checks every data/*.bin path up front and panics on -1. These
         * resolve against the real FST; a genuinely missing path still returns -1. */
    MP6_LOG_ONCE("DVD", "DVDConvertPathToEntrynum");
    return mp6_dvd_path_to_entrynum(pathPtr);
}

/* One place that both prints the existing "[BOOT] OSLink: bound X prolog/
 * epilog" line (unchanged wording -- docs/W01_INTEGRATION.md's pass oracle
 * greps for it verbatim) and publishes it as a `dll.bound` game event
 * (include/mp6_events.h). Posting from here rather than relying on
 * shims_manual.c's OSReport tap because these lines are printf, not
 * OSReport -- a direct post at the seam that already knows the fact is
 * both cheaper and impossible to desynchronise from the printed text. */
static void mp6_dll_bridge_report_bound(const char *moduleName)
{
#ifdef __EMSCRIPTEN__
    /* A pending browser update can restart only at a menu. Release builds
     * have no event log to derive the active scene from. */
    EM_ASM({ if (Module.mp6SceneChanged) Module.mp6SceneChanged(UTF8ToString($0)); }, moduleName);
#endif
#if MP6_INPUT_SCRIPTS
    printf("[BOOT] OSLink: bound %s prolog/epilog\n", moduleName);
    mp6_event_post("dll.bound", 0, moduleName);
#else
    (void)moduleName;
#endif
}

/* The first-launch shader build's order after the launcher menus
 * (main_native.c; scene ids are overlay numbers): what a player reaches first
 * -- title, file and mode select, party setup, the boards and the screens
 * every board round shows -- before the minigames and everything else. In
 * the background the build reaches these first. */
uint32_t mp6_shader_warmup_scene_order(const uint32_t **scenes)
{
    static const uint32_t order[] = {
        DLL_bootdll, DLL_openingdll, DLL_fileseldll, DLL_selmenuDLL, DLL_mdseldll, DLL_mdpartydll,
        DLL_optiondll, DLL_w01dll, DLL_w02dll, DLL_w03dll, DLL_w04dll, DLL_w05dll, DLL_w06dll,
        DLL_w10dll, DLL_w11dll, DLL_instdll, DLL_resultdll, DLL_mdpresultdll, DLL_partyresultdll,
    };
    *scenes = order;
    return (uint32_t)(sizeof(order) / sizeof(order[0]));
}

BOOL OSLink(OSModuleInfo *newModule, void *bss)
{
    MP6_LOG_ONCE("OS", "OSLink");
    (void)bss;
    /* Tell the renderer which scene (overlay) is loading: it builds the
     * shaders recorded for that scene now, on its compile threads, while the
     * scene loads -- before its first frames need them (unified pipeline
     * cache, compat/aurora/base/0088; docs/SHADER_CACHE.md). */
    aurora_set_pipeline_scene((u32)omcurovl);
    {
        OSModuleHeader *hdr = (OSModuleHeader *)newModule; /* info is the 1st member */
        unsigned dll = (unsigned)(hdr->info.id - 0xD11C0000u);
        const Mp6RecoveredDll *recovered = mp6_recovered_dll_by_id(dll);
        if (recovered != NULL) {
            hdr->prolog = (u32)(uintptr_t)recovered->prolog;
            hdr->epilog = (u32)(uintptr_t)recovered->epilog;
            mp6_dll_bridge_report_bound(recovered->name);
            return TRUE;
        }
        switch (dll) {
            case MP6_DLL_BOOT:
                hdr->prolog = (u32)(uintptr_t)&bootDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&bootDll_epilog;
                mp6_dll_bridge_report_bound("bootDll");
                return TRUE;
            case MP6_DLL_SELMENU:
                hdr->prolog = (u32)(uintptr_t)&selmenuDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&selmenuDll_epilog;
                mp6_dll_bridge_report_bound("selmenuDll");
                return TRUE;
            case MP6_DLL_FILESEL:
                hdr->prolog = (u32)(uintptr_t)&fileselDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&fileselDll_epilog;
                mp6_dll_bridge_report_bound("fileselDll");
                return TRUE;
            case MP6_DLL_MDSEL:
                /* Real mode select. */
                hdr->prolog = (u32)(uintptr_t)&mdselDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&mdselDll_epilog;
                mp6_dll_bridge_report_bound("mdselDll");
                return TRUE;
            case MP6_DLL_MDPARTY:
                /* Real party-mode setup. */
                hdr->prolog = (u32)(uintptr_t)&mdpartyDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&mdpartyDll_epilog;
                mp6_dll_bridge_report_bound("mdpartyDll");
                return TRUE;
            case MP6_DLL_MDPRESULT:
                hdr->prolog = (u32)(uintptr_t)&mdpresultDll_prolog;
                hdr->epilog = (u32)(uintptr_t)&mdpresultDll_epilog;
                mp6_dll_bridge_report_bound("mdpresultDll");
                return TRUE;
            case MP6_DLL_W01:
                hdr->prolog = (u32)(uintptr_t)&w01Dll_prolog;
                hdr->epilog = (u32)(uintptr_t)&w01Dll_epilog;
                mp6_dll_bridge_report_bound("w01Dll");
                return TRUE;
            default:
                /* Every overlay the game calls is compiled in (the decomp is
                 * complete). Reaching here is a port bug: say which and stop,
                 * never jump into the header's unrelocated disc bytes. */
                fprintf(stderr, "[FATAL] OSLink: module id 0x%08x has no native build\n",
                        (unsigned)hdr->info.id);
                fflush(stderr);
                abort();
        }
    }
}

BOOL OSUnlink(OSModuleInfo *oldModule)
{
    MP6_LOG_ONCE("OS", "OSUnlink");
    (void)oldModule;
    return TRUE;
}
