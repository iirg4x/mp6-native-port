"""Static contract for native-storybook animation suppression."""

from pathlib import Path
import re
import unittest

from tests.source_tokens import compact_source

ROOT = Path(__file__).resolve().parents[1]


class StorybookSemanticAnimationTests(unittest.TestCase):
    def test_retained_sky_keeps_palette_slots_stable_during_motion(self):
        view = compact_source((ROOT / "src/gx/ui/storybook_view.hpp").read_text(encoding="utf-8"))
        start = view.index(compact_source("for(const auto& dot:dots)"))
        dots = view[start:view.index(compact_source("// A complete night sky"), start)]
        # Only the immutable birthplace may remove an instance from the mesh.
        # Filtering after drift would change the cached palette slot mapping.
        self.assertLess(dots.index(compact_source("float x=dot.x")), dots.index("if(x<860)continue;"))
        self.assertLess(dots.index("if(x<860)continue;"), dots.index("x+=std::sin"))
        for palette, end in (("dotMesh", "// A complete night sky"),
                             ("starMesh", "mLayer=Layer::Day;"),
                             ("balloonMesh", "if(balloonMesh)end_sky_mesh")):
            start = view.index(f"if({palette}){{")
            branch = view[start:view.index(compact_source(end), start)]
            self.assertIn(compact_source("const float visible=hidden?0.f:1.f;"), branch)
            # Dynamic visibility is zero coverage, never omitted palette slots.
            self.assertLess(branch.index("continue;"), branch.index("if(hidden)continue;"))
        self.assertIn(compact_source("SkyMeshGroup* starMesh=dotMesh;"), view)
        self.assertIn(compact_source("SkyMeshGroup* balloonMesh=dotMesh;"), view)
        self.assertEqual(view.count("end_sky_mesh(*"), 1)
        transform = view[
            view.index(compact_source("auto& transform=group.batches")) : view.index(
                compact_source("void end_sky_mesh")
            )
        ]
        self.assertLess(transform.index("if(!ink.alpha){transform={};return;}"), transform.index("std::cos(angle)"))

    def test_cloud_drift_stays_subpixel_and_hosts_keep_adjacent_batching(self):
        view = compact_source((ROOT / "src/gx/ui/storybook_view.hpp").read_text(encoding="utf-8"))
        foreground = view[
            view.index(compact_source("void foreground(float t)")) : view.index(
                compact_source("void footer()")
            )
        ]
        self.assertIn("x-6+drift", foreground)
        self.assertNotIn("mOffset", foreground)
        self.assertNotIn("retained(", foreground)

    def test_skipped_mask_margins_have_exact_zero_coverage(self):
        from PIL import Image

        with Image.open(ROOT / "res/menu/storybook/zigzag-mask.png") as image:
            image = image.convert("RGBA")
            for y in range(image.height):
                self.assertEqual(image.getpixel((0, y)), (0, 0, 0, 255))
                self.assertEqual(image.getpixel((image.width - 1, y)), (255, 255, 255, 255))
        view = compact_source((ROOT / "src/gx/ui/storybook_view.hpp").read_text(encoding="utf-8"))
        self.assertIn("tile.uv.w==0.f", view)
        self.assertIn("mLayer==Layer::Day&&tile.uv.x==1.f", view)
        self.assertIn("mLayer==Layer::Night&&tile.uv.x==0.f", view)
        self.assertIn("if(oppositeSolidMargin)continue;", view)

    def test_only_native_painter_draws_the_footer_and_no_document_effects(self):
        css = (ROOT / "res/rml/settings.rcss").read_text(encoding="utf-8")
        self.assertNotIn("settings-footer", css)
        shell = css.split("window.party-settings {", 1)[1].split("}", 1)[0]
        for effect in ("backdrop-filter", "filter", "box-shadow", "transform", "transition"):
            self.assertIn(f"{effect}: none;", shell)
        self.assertIn("background-color: transparent;", shell)

    def test_hidden_startup_layout_uses_the_runtime_font_size(self):
        source = (ROOT / "src/gx/ui/settings_window.cpp").read_text(encoding="utf-8")
        preload = (ROOT / "src/gx/ui/settings_preload.cpp").read_text(encoding="utf-8")
        start = source.index("SettingsWindow::SettingsWindow(")
        self.assertIn("aurora::window::get_window_size()", preload)
        self.assertIn("context->SetDimensions(originalDimensions)", preload)
        self.assertLess(preload.index("native_fb_width"), preload.index("StorybookView::preload_resources"))
        constructor = source[start:source.index("void SettingsWindow::build_shell()", start)]
        self.assertLess(constructor.index("update_layout();"), constructor.index("build_shell();"))
        self.assertIn('mRoot->SetProperty("font-size",', source)
        self.assertIn("warmup.mDocument->UpdateDocument();", preload)
        self.assertLess(preload.index("warmup.mDocument->UpdateDocument();"),
                        preload.index("context->Update();"))
        self.assertIn("const float fontPx = settings_font_pixels(size, dpi);", source)
        for forbidden in ("->Show(", ".show(", "push_document", "cfg_save", "->enter("):
            self.assertNotIn(forbidden, preload)

    def test_live_preview_has_only_one_layout_owner(self):
        source = (ROOT / "src/gx/ui/settings_window.cpp").read_text(encoding="utf-8")
        header = (ROOT / "src/gx/ui/settings.hpp").read_text(encoding="utf-8")
        view = compact_source((ROOT / "src/gx/ui/storybook_view.hpp").read_text(encoding="utf-8"))
        # The obsolete display:none preview always measures zero. Retrying
        # its width/height writes dirtied the complete document every present.
        for obsolete in ("mPreviewImage", "mPreviewFrameWidth", "mPreviewViewportWidth"):
            self.assertNotIn(obsolete, source)
            self.assertNotIn(obsolete, header)
        self.assertIn("aurora::rmlui::scene_dimensions()", view)
        self.assertIn("if(scene!=mLastScene)", view)
        self.assertIn("++mPhotoRevision", view)
        self.assertIn("mp6scene://live", view)

    def test_hidden_controls_support_focus_without_painting_or_animating(self):
        css = (ROOT / "res/rml/settings.rcss").read_text(encoding="utf-8")
        start = css.index("#window.native-storybook tab-bar,")
        selectors, rules = css[start:].split("}", 1)[0].split("{")
        for element in ("tab-bar", "content"):
            self.assertIn(f"#window.native-storybook {element}", selectors)
            self.assertIn(f"#window.native-storybook {element} *", selectors)
        self.assertNotIn("storybook-view", selectors)
        self.assertNotIn("display: none", rules)
        self.assertIn("opacity: 0;", rules)
        for prop in ("pointer-events", "animation", "transition", "filter", "box-shadow", "transform"):
            self.assertIn(f"{prop}: none;", rules)
        self.assertNotIn("pane.settings-detail", css)


if __name__ == "__main__":
    unittest.main()
