"""Source-level isolation for recovered C++ RELs.

Keep each original translation unit, but compile its REL headers and definitions
inside one module namespace. Engine and standard-library headers are included
first at global scope. This works with COFF, ELF and wasm without symbol tools.
"""
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
MODULE_FLAG = '-DMP6_CPP_MODULE='
INCLUDES = re.compile(r'^\s*#\s*include\s*[<"]([^>"\n]+)[>"]', re.M)
STANDARD_HEADERS = set(('assert.h ctype.h float.h limits.h math.h stdarg.h stdbool.h '
                        'stddef.h stdint.h stdio.h stdlib.h string.h time.h '
                        'algorithm array bitset cmath cstddef cstdint cstdio cstdlib '
                        'cstring deque functional iterator limits list map memory new '
                        'queue set stack string type_traits utility vector').split())

# Explicit inventory: do not pick up newly recovered sources automatically.
MODULES = {
    'm605DLL': (
        'entry.cpp', 'animation_owner.cpp', 'board_view.cpp', 'falling_rock.cpp',
        'scene_controller.cpp', 'particle.cpp', 'scene_stage.cpp', 'timed_model_object.cpp',
        'player_states.cpp', 'player_character.cpp', 'motion_controller.cpp',
        'particle_effect.cpp',
    ),
    'm610DLL': (
        'capture_effect.cpp', 'camera_transition.cpp', 'playing_piece.cpp', 'path_follower.cpp',
        'rigid_box.cpp', 'collision_node.cpp', 'model_group.cpp', 'scene_models.cpp',
        'effect_manager.cpp', 'torch_effect.cpp', 'scene_owner.cpp', 'quad_check.cpp',
        'ground_sprite.cpp', 'segment_distance.cpp', 'scene_create.cpp',
        'position_correction.cpp', 'particle_motion.cpp',
    ),
    'm611DLL': (
        'angle.c', 'random_motion.cpp', 'minigame_thread_owner.cpp', 'motion_effect.cpp',
        'module_setup.cpp', 'camera.cpp', 'particle_effect.cpp', 'lighting.cpp',
        'text_particles.cpp', 'player.cpp', 'score_controller.cpp', 'texture_motion.cpp',
        'motion_candidates.cpp', 'heap_size.cpp',
    ),
    'm623DLL': (
        'scene_entry.cpp', 'scene_setup.cpp', 'scene_models.cpp', 'particle_effects.cpp',
        'particle_update.cpp', 'item_effects.cpp', 'score.cpp', 'player_state.cpp',
        'target_input.cpp', 'scene_camera.cpp', 'player_body.cpp', 'circle_draw.cpp',
        'player_table_1vs3.cpp',
    ),
    'm628DLL': (
        'act_player.cpp', 'sphere_overlap.cpp', 'shape_overlap.cpp', 'player_controllers.cpp',
        'effects.cpp', 'round_resources.cpp', 'scene_thread.cpp', 'object_tracker.cpp',
        'board_positions_light.cpp', 'module_entry.cpp', 'camera_setup.cpp', 'scene_model.cpp',
        'actor.cpp', 'scene_includes.cpp',
    ),
    'm634DLL': (
        'act_player.cpp', 'collision_shape.cpp', 'choice_control.cpp', 'texture_controller.cpp',
        'motion_effect.cpp', 'sprite_animation.cpp', 'game_manager.cpp', 'player_setup.cpp',
        'scene_callback.cpp', 'scene_event.cpp', 'motion_event.cpp', 'model_cleanup.cpp',
        'scene_object.cpp', 'scene.cpp', 'character_motion.cpp', 'scene_setup.cpp', 'camera.cpp',
        'object_work.cpp', 'sound_sequence.cpp',
    ),
    'm673DLL': (
        'collision_shapes.cpp', 'vector_check.cpp', 'computer_direction.cpp',
        'particle_emitter.cpp', 'animation_resources.cpp', 'scene_init.cpp',
        'position_table.cpp', 'ground_sprite.cpp', 'moving_actor.cpp', 'follow_effect.cpp',
        'module_setup.cpp', 'camera.cpp', 'event_scene_objects.cpp', 'player_actor.cpp',
        'particle_effect.cpp',
    ),
    'm677DLL': (
        'route_runner.cpp', 'bubble_falls_model.cpp', 'seer_terror_camera.cpp',
        'player_input_interface.cpp', 'camera_facing_scene_models.cpp',
        'particle_model_effect.cpp', 'particle_animations.cpp', 'rope_release_sequence.cpp',
        'golden_koopa_event.cpp', 'stage_rotation_event.cpp', 'taru_falls_event.cpp',
        'dossun_falls_event.cpp', 'jump_up_event.cpp', 'tarai_falls_event.cpp',
        'pitfall_event.cpp', 'togezoh_falls_event.cpp', 'meteoric_fall_event.cpp',
        'bubble_falls_event.cpp', 'bomb_hey_falls_event.cpp', 'wan_wan_chase_event.cpp',
        'coins_stolen_event.cpp', 'coins_get_event.cpp', 'kinoko_get_event.cpp',
        'koopa_falls_event.cpp', 'koopa_bomb_event.cpp', 'event_table.cpp',
        'seer_terror_scene.cpp', 'event_base.cpp', 'board_view.cpp', 'icon.cpp',
        'host_character.cpp', 'board_setup.cpp', 'map.cpp', 'message_sequence_window.cpp',
        'material_colors.cpp', 'screen_capture_projection.cpp', 'player_work.cpp',
        'rope.cpp', 'trail_burst.cpp', 'path_follower.cpp',
    ),
 'm622DLL': ('player.cpp',
             'minigame_thread_owner.cpp',
             'scene.cpp',
             'main.cpp',
             'camera_owner.cpp',
             'singleton_callback_owner.cpp',
             'model_setup_owner.cpp',
             'score_display_owner.cpp',
             'texture_capture_owner.cpp'),
 'm654DLL': ('camera.cpp',
             'cpu_control.cpp',
             'man_map.cpp',
             'module_root.cpp',
             'pad_control.cpp',
             'player.cpp',
             'scene_object_owner.cpp',
             'score_display.cpp',
             'sprite_draw.cpp',
             'switch_panel.cpp'),
 'm652DLL': ('camera_arc_motion.cpp',
             'camera_view.cpp',
             'computer_control.cpp',
             'game_owner.cpp',
             'man_map.cpp',
             'item.cpp',
             'player.cpp',
             'root.cpp'),
 'm681DLL': ('board_setup.cpp',
             'camera_sequence.cpp',
             'character_model.cpp',
             'game_controller.cpp',
             'game_sequence.cpp',
             'game_start.cpp',
             'model_pair.cpp',
             'model_resource.cpp',
             'monitor.cpp',
             'motion_object.cpp',
             'player.cpp',
             'player_input.cpp',
             'texture_circle.cpp'),
 'm603DLL': ('angle.cpp',
             'draw_dispatch.cpp',
             'draw_node.cpp',
             'heap_config.c',
             'minigame.cpp',
             'minigame_init.cpp',
             'motion_model.cpp',
             'player.cpp',
             'score_sprite.cpp',
             'shadow_model.cpp',
             'singleton_lifetime.cpp',
             'ufo.cpp',
             'zako.cpp'),
 'm672DLL': ('collision_object.cpp',
             'effect_motion.cpp',
             'module_setup.cpp',
             'particle_effect.cpp',
             'particles.cpp',
             'player.cpp',
             'player_controller.cpp',
             'resources.cpp',
             'scene_effects.cpp',
             'scene_sequence.cpp',
             'singleton_node.cpp',
             'sprite_draw.cpp',
             'sprite_transform.cpp',
             'camera_owner.cpp'),
 'm648DLL': ('angle_difference.cpp',
             'animation_owners.cpp',
             'camera_follow.cpp',
             'first_list_object.cpp',
             'heap_settings.cpp',
             'kuribo.cpp',
             'light_shadow.cpp',
             'multi_model_owner.cpp',
             'particle_update.cpp',
             'player.cpp',
             'scene.cpp',
             'scene_create.cpp',
             'timer_owner_create.cpp'),
 'm653DLL': ('boundary_plane.cpp',
             'camera_controller.cpp',
             'collision_sphere.cpp',
             'minigame_setup.cpp',
             'model_sequence.cpp',
             'dossun.cpp',
             'particle_effects.cpp',
             'player_motion.cpp',
             'player_steering.cpp',
             'resource_owner.cpp',
             'car.cpp',
             'game_controller.cpp'),
 'm624DLL': ('actor_route_update.cpp',
             'actor_sequence.cpp',
             'camera_transition.cpp',
             'heap_capacity.cpp',
             'module_lifetime.cpp',
             'node_callbacks.cpp',
             'pad_control.cpp',
             'man_map.cpp',
             'scene_start.cpp',
             'attacker.cpp',
             'player.cpp',
             'player_runner.cpp'),
 'm639DLL': ('camera_owner.cpp',
             'charger.cpp',
             'game_master.cpp',
             'toudai.cpp',
             'line_object.cpp',
             'man_map.cpp',
             'material_animation.cpp',
             'mode_selection.cpp',
             'model_pair_owner.cpp',
             'participant_owner.cpp',
             'player.cpp',
             'resource_parameters.cpp',
             'shadow_fit.cpp',
             'control.cpp'),
 'm604DLL': ('animation_menu.cpp',
             'camera_setup.cpp',
             'game_sequence.cpp',
             'lens_flare.cpp',
             'manager_start.cpp',
             'misc.cpp',
             'opening_effect.cpp',
             'particle_motion.cpp',
             'patapata.cpp',
             'player.cpp',
             'player_input.cpp',
             'score_display.cpp',
             'score_particle.cpp',
             'screen_projection.cpp',
             'stage.cpp',
             'particle_effects.cpp'),
 'm655DLL': ('board_view_setup.cpp',
             'man_map.cpp',
             'goal.cpp',
             'icon.cpp',
             'heiho.cpp',
             'motion_timing.cpp',
             'rope.cpp',
             'screen_sprite_work.cpp',
             'sequence.cpp',
             'camera.cpp',
             'player.cpp'),
 'm671DLL': ('collision.cpp',
             'control.cpp',
             'particle_effect.cpp',
             'player.cpp',
             'position_table.cpp',
             'resources.cpp',
             'scene_object.cpp',
             'sprite.cpp',
             'animation_owner.cpp',
             'callback_receiver.cpp',
             'object_setup.cpp',
             'camera_owner.cpp')}
FRAMEWORK = {
    'm605DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'camera.cpp', 'camera_ut0.cpp', 'camera_ut1.cpp',
        'category_sphere.cpp', 'chara.cpp', 'chara_motion.cpp', 'debug.cpp', 'event.cpp',
        'event_hm.cpp', 'game_object.cpp', 'game_object_man.cpp', 'hu_archive.cpp',
        'memory_manager.cpp', 'free.cpp', 'linknode.cpp', 'list_object.cpp', 'minigame_core.cpp',
        'misc_diff_deg.cpp', 'misc_rotarc.cpp', 'model.cpp', 'mt19937.cpp', 'octtree.cpp',
        'octtree_debug.cpp', 'octtree_man.cpp', 'particle.cpp', 'plane.cpp', 'p_chara.cpp',
        'p_info.cpp', 'random.cpp', 'scene_shadow.cpp', 'sphere.cpp', 'startup.cpp',
        'subthread.cpp', 'thread.cpp', 'tri_colli.cpp',
    ),
    'm610DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'camera.cpp', 'camera_ut0.cpp', 'camera_ut1.cpp',
        'category_sphere.cpp', 'chara.cpp', 'chara_motion.cpp', 'debug_geometry.cpp', 'debug.cpp',
        'event.cpp', 'event_hm.cpp', 'game_object.cpp', 'game_object_man.cpp', 'gxdl.cpp',
        'hu_archive.cpp', 'memory_manager.cpp', 'free.cpp', 'linknode.cpp', 'minigame_core.cpp',
        'misc_rotarc.cpp', 'model.cpp', 'mt19937.cpp', 'octtree.cpp', 'octtree_debug.cpp',
        'octtree_man.cpp', 'particle.cpp', 'plane.cpp', 'p_chara.cpp', 'p_info.cpp', 'random.cpp',
        'sphere.cpp', 'startup.cpp', 'subthread.cpp', 'thread.cpp', 'timer.cpp', 'tri_colli.cpp',
    ),
    'm611DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'camera.cpp', 'camera_ut0.cpp', 'camera_ut1.cpp',
        'category_sphere.cpp', 'debug.cpp', 'event.cpp', 'game_object.cpp', 'game_object_man.cpp',
        'memory_manager.cpp', 'free.cpp', 'linknode.cpp', 'list_object.cpp', 'minigame_core.cpp',
        'model.cpp', 'mt19937.cpp', 'p_info.cpp', 'random.cpp', 'scene_shadow.cpp', 'startup.cpp',
        'subthread.cpp', 'thread.cpp', 'timer.cpp',
    ),
    'm623DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'camera.cpp', 'camera_ut0.cpp', 'camera_ut1.cpp',
        'category_sphere.cpp', 'chara.cpp', 'chara_motion.cpp', 'debug_geometry.cpp', 'debug.cpp',
        'event.cpp', 'game_object.cpp', 'game_object_man.cpp', 'gxdl.cpp', 'hu_archive.cpp',
        'memory_manager.cpp', 'free.cpp', 'linknode.cpp', 'list_object.cpp', 'minigame_core.cpp',
        'misc_diff_deg.cpp', 'misc_rotarc.cpp', 'model.cpp', 'mt19937.cpp', 'octtree.cpp',
        'octtree_debug.cpp', 'octtree_man.cpp', 'particle.cpp', 'plane.cpp', 'p_chara.cpp',
        'p_info.cpp', 'random.cpp', 'scene_shadow.cpp', 'sphere.cpp', 'startup.cpp',
        'subthread.cpp', 'thread.cpp', 'tri_colli.cpp',
    ),
    'm628DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'pad_control.cpp', 'camera.cpp', 'chara.cpp',
        'chara_motion.cpp', 'event.cpp', 'event_hm.cpp', 'game_object.cpp', 'game_object2.cpp',
        'game_object_man.cpp', 'memory_manager.cpp', 'free.cpp', 'linknode.cpp',
        'minigame_core.cpp', 'model.cpp', 'mt19937.cpp', 'p_chara.cpp', 'p_info.cpp',
        'random.cpp', 'startup.cpp', 'subthread.cpp', 'thread.cpp', 'timer.cpp',
    ),
    'm634DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'pad_control.cpp', 'camera.cpp', 'event.cpp', 'event_hm.cpp',
        'game_object.cpp', 'game_object2.cpp', 'game_object_man.cpp', 'memory_manager.cpp',
        'free.cpp', 'linknode.cpp', 'minigame_core.cpp', 'model.cpp', 'mt19937.cpp', 'random.cpp',
        'startup.cpp', 'subthread.cpp', 'thread.cpp', 'timer.cpp',
    ),
    'm673DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'pad_control.cpp', 'camera.cpp',
        'camera_ut1.cpp', 'debug.cpp', 'event.cpp', 'event_hm.cpp', 'game_object.cpp',
        'game_object2.cpp', 'game_object_man.cpp', 'memory_manager.cpp', 'free.cpp',
        'linknode.cpp', 'minigame_core.cpp', 'model.cpp', 'model_motion.cpp', 'mt19937.cpp',
        'particle.cpp', 'random.cpp', 'startup.cpp', 'subthread.cpp', 'thread.cpp', 'timer.cpp',
    ),
    'm677DLL': (
        'sound.c', 'heap.cpp', 'new.cpp', 'camera.cpp', 'camera_ut0.cpp', 'camera_ut1.cpp',
        'category_sphere.cpp', 'chara.cpp', 'chara_motion.cpp', 'debug.cpp', 'event.cpp',
        'event_hm.cpp', 'game_object.cpp', 'game_object2.cpp', 'game_object_man.cpp',
        'memory_manager.cpp', 'free.cpp', 'linknode.cpp', 'minigame_core.cpp', 'model.cpp',
        'model_motion.cpp', 'mt19937.cpp', 'p_chara.cpp', 'p_info.cpp', 'random.cpp',
        'scene_shadow.cpp', 'startup.cpp', 'subthread.cpp', 'thread.cpp', 'timer.cpp',
    ),
 'm622DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut1.cpp',
             'debug.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'random.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm654DLL': ('player_table_1vs1.cpp',
             'sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'p_info.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm652DLL': ('player_table_1vs1.cpp',
             'sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'p_info.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm681DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'chara.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object2.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'model_motion.cpp',
             'mt19937.cpp',
             'p_chara.cpp',
             'p_info.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp'),
 'm603DLL': ('heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm672DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'pad_control.cpp',
             'camera.cpp',
             'event.cpp',
             'event_hm.cpp',
             'game_object.cpp',
             'game_object2.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'model_motion.cpp',
             'mt19937.cpp',
             'particle.cpp',
             'random.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm648DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm653DLL': ('player_table_1vs1.cpp',
             'sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'chara.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'event_hm.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'particle.cpp',
             'plane.cpp',
             'p_chara.cpp',
             'p_info.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'sphere.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm624DLL': ('player_table_1vs1.cpp',
             'sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object_man.cpp',
             'handle.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm639DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'chara.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'game_object.cpp',
             'game_object2.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'p_chara.cpp',
             'p_info.cpp',
             'random.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm604DLL': ('heap.cpp',
             'new.cpp',
             'camera.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'mt19937.cpp',
             'random.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm655DLL': ('player_table_1vs1.cpp',
             'sound.c',
             'heap.cpp',
             'new.cpp',
             'camera.cpp',
             'camera_ut0.cpp',
             'camera_ut1.cpp',
             'category_sphere.cpp',
             'chara.cpp',
             'chara_motion.cpp',
             'debug.cpp',
             'event.cpp',
             'event_hm.cpp',
             'game_object.cpp',
             'game_object2.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'list_object.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'model_motion.cpp',
             'mt19937.cpp',
             'p_chara.cpp',
             'p_info.cpp',
             'random.cpp',
             'scene_shadow.cpp',
             'sphere.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp',
             'timer.cpp'),
 'm671DLL': ('sound.c',
             'heap.cpp',
             'new.cpp',
             'pad_control.cpp',
             'camera.cpp',
             'event.cpp',
             'event_hm.cpp',
             'game_object.cpp',
             'game_object2.cpp',
             'game_object_man.cpp',
             'memory_manager.cpp',
             'free.cpp',
             'linknode.cpp',
             'minigame_core.cpp',
             'model.cpp',
             'model_motion.cpp',
             'mt19937.cpp',
             'particle.cpp',
             'random.cpp',
             'startup.cpp',
             'subthread.cpp',
             'thread.cpp')}

# Retail compiler overrides for the framework units shared by these two RELs.
SIGNED_CHAR_FRAMEWORK = {
    'm673DLL': {'free.cpp', 'memory_manager.cpp', 'model.cpp', 'model_motion.cpp',
                'pad_control.cpp'},
    'm677DLL': set(FRAMEWORK['m677DLL']) - {'sound.c'},
}


def owner(flags):
    return next((f[len(MODULE_FLAG):] for f in flags if f.startswith(MODULE_FLAG)), None)


def prefix(module):
    return module.lower().removesuffix('dll')


def namespace_ast(text, namespace):
    """Read the owning namespace blocks from a filtered Clang JSON AST."""
    # Clang emits each matching namespace reopening or unrelated template
    # specialization as a separate JSON document.
    decoder = json.JSONDecoder()
    declarations = []
    offset = 0
    while offset < len(text):
        if text[offset].isspace():
            offset += 1
            continue
        node, offset = decoder.raw_decode(text, offset)
        if node.get('kind') == 'NamespaceDecl' and node.get('name') == namespace:
            declarations.append(node)
    if not declarations:
        raise ValueError(f'Clang AST did not contain namespace {namespace}')
    return {'kind': 'TranslationUnitDecl', 'inner': declarations}


def sources(decomp):
    for module, units in MODULES.items():
        name = prefix(module)
        flags = [MODULE_FLAG + name, '-fsigned-char']
        flags += ['-D' + symbol + '=' + name + '_' + symbol.lstrip('_')
                  for symbol in ('ObjectSetup', '_prolog', '_epilog', '_ctors', '_dtors')]
        # Some recovered C++ declarations deliberately retain C linkage.
        files = [Path(decomp) / f'src/REL/{module}/{unit}' for unit in units]
        files += list((Path(decomp) / 'include/REL' / module).glob('*.h'))
        names = set()
        for path in files:
            names.update(re.findall(r'\b(?:fn_1_|lbl_1_)\w+', path.read_text(encoding='utf-8')))
        flags += ['-D' + symbol + '=' + name + '_' + symbol for symbol in sorted(names)]
        for unit in units:
            yield f'src/REL/{module}/{unit}', flags
        signed_units = SIGNED_CHAR_FRAMEWORK.get(module, ())
        for unit in FRAMEWORK.get(module, ()):
            unit_flags = flags if unit in signed_units else flags + ['-funsigned-char']
            yield f'src/REL/framework/{unit}', unit_flags


def _resolved(rel, decomp, patched):
    candidate = Path(patched) / rel
    return candidate if candidate.is_file() else Path(decomp) / rel


def external_headers(rel, decomp, patched):
    """Preinclude only the engine/stdlib boundary of this TU's REL headers."""
    result, seen = [], set()

    def visit(path):
        if path in seen:
            return
        seen.add(path)
        text = path.read_text(encoding='utf-8')
        for include in INCLUDES.findall(text):
            if include.startswith('REL/'):
                visit(_resolved('include/' + include, decomp, patched))
            elif include.startswith('mp6_rel_'):
                visit(ROOT / 'include' / include)
            elif include not in result:
                # Framework assertion declarations are REL-local, unlike SDK APIs.
                result.append(include)

    visit(_resolved(rel, decomp, patched))
    return result


def prepare_source(rel, flags, *, decomp=None, patched=None, output=None):
    """Return the generated namespace wrapper, rewriting it only on changes."""
    import build
    decomp = decomp or build.DECOMP
    patched = patched or build.PATCHED_SRC_DIR
    name = owner(flags)
    if not name:
        raise ValueError('C++ REL source has no module owner')
    # Wrappers embed absolute source paths. An isolated patched tree must
    # never overwrite the wrappers consumed by another build.
    wrapper_dir = Path(output) if output else Path(patched).parent / 'cpp-rel'
    target = wrapper_dir / name / (rel.replace('/', '__') + '.cpp')
    headers = external_headers(rel, decomp, patched)
    # Standard headers must never be parsed within a game namespace or C linkage.
    standard = [h for h in headers if h in STANDARD_HEADERS or h.startswith('sys/')]
    engine = [h for h in headers if h not in standard]
    source = _resolved(rel, decomp, patched).resolve().as_posix()
    text = '// Generated by tools/native_cpp_overlays.py; do not edit.\n'
    # The forced C compatibility header aliases the C++ keyword for C units.
    # Never let that macro alter libc++'s nullptr_t or the recovered C++ code.
    text += '#ifdef nullptr\n#undef nullptr\n#endif\n'
    framework = any(prefix(module) == name for module in FRAMEWORK)
    if framework:
        text += ''.join(f'#include <{h}>\n' for h in
                        ('new', 'memory', 'vector', 'list', 'map', 'set', 'queue', 'deque',
                         'cstddef', 'cstdint', 'cstdlib', 'cstring', 'limits', 'type_traits', 'utility', 'functional'))
    text += ''.join(f'#include <{h}>\n' for h in standard)
    text += 'extern "C" {\n' + ''.join(f'#include "{h}"\n' for h in engine) + '}\n'
    text += f'namespace mp6_rel_{name} {{\n'
    if framework:
        text += '#include "mp6_rel_allocator.h"\n'
        text += '#include "mp6_rel_cpp_state.h"\n'
    text += f'#include "{source}"\n}}\n'
    if framework and rel == 'src/REL/framework/startup.cpp':
        module = next(m for m in FRAMEWORK if prefix(m) == name)
        # The synthetic REL owns initialization and teardown independently
        # of the executable's init/atexit tables.
        framework_units = [f'src/REL/framework/{u}' for u in FRAMEWORK[module]
                           if u != 'startup.cpp']
        game_units = [f'src/REL/{module}/{u}' for u in MODULES[module]]
        if module in ('m673DLL', 'm677DLL'):
            # Their retail ctor tables list the game objects before the framework.
            relatives = game_units + framework_units
        else:
            relatives = framework_units + game_units
        hooks = ['mp6_state_' + Path(r).parts[2] + '_' + Path(r).stem for r in relatives]
        text = text.removesuffix('}\n') + 'static bool mp6_rel_live;\n'
        for hook in hooks:
            text += f'void {hook}_reset(); void {hook}_construct(); void {hook}_destroy();\n'
        text += 'void mp6_rel_shutdown() {\n    if (!mp6_rel_live) return;\n'
        text += ('    if (MinigameCore::self) {\n'
                 '        MinigameCore *game = MinigameCore::self;\n'
                 '        game->finishGame();\n        delete game;\n    }\n')
        text += ''.join(f'    {hook}_destroy();\n' for hook in reversed(hooks))
        text += '    mp6_rel_reset_singletons();\n    releaseHeapMemory();\n    mp6_rel_live = false;\n}\n'
        text += 'void mp6_rel_initialize() {\n    mp6_rel_shutdown();\n'
        text += ''.join(f'    {hook}_reset();\n' for hook in hooks)
        text += ''.join(f'    {hook}_construct();\n' for hook in hooks)
        text += '    mp6_rel_live = true;\n}\n}\n'
        text += f'extern "C" void mp6_{name}_reset(void) {{ mp6_rel_{name}::mp6_rel_initialize(); }}\n'
        text += f'extern "C" void mp6_{name}_unload(void) {{ mp6_rel_{name}::mp6_rel_shutdown(); }}\n'
    target.parent.mkdir(parents=True, exist_ok=True)
    if not target.is_file() or target.read_text(encoding='utf-8') != text:
        target.write_text(text, encoding='utf-8', newline='\n')
    return str(target)
