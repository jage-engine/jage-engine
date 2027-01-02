/* The engine's C ABI for C++ modules and C# (manual chapter 22); the lists below are the single source. */
#ifndef JAGE_SCRIPTING_ABI_H
#define JAGE_SCRIPTING_ABI_H

#include <stddef.h>
#include <stdint.h>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

#define JAGE_ABI_VERSION 3u

#if defined(_WIN32)
#define JAGE_ABI_EXPORT __declspec(dllexport)
#else
#define JAGE_ABI_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct JageWorld JageWorld;       /* an ecs::World */
typedef struct JageSim JageSim;           /* a simulation (sim::Simulation) with its script systems */
typedef struct JageQuery JageQuery;       /* an ecs::Query */
typedef struct JageChunk JageChunk;       /* an ecs::ChunkView, valid for one chunk call or until the query refreshes */
typedef struct JageCommands JageCommands; /* an ecs::CommandBuffer */

/* Schema kinds (jage::schema::Kind), the field kinds of JageFieldDesc. */
#define JAGE_KINDS(K)                                                                                                       \
    K(Bool, 0) K(I8, 1) K(I16, 2) K(I32, 3) K(I64, 4) K(U8, 5) K(U16, 6) K(U32, 7) K(U64, 8) K(F32, 9) K(F64, 10)          \
    K(Vec2, 11) K(Vec3, 12) K(Vec4, 13) K(Quat, 14) K(Color, 15) K(StringId, 16) K(Enum, 17) K(EntityRef, 18)                \
    K(AssetRef, 19) K(Struct, 20) K(Buffer, 21) K(Vec3d, 22) K(Quatd, 23) K(LocalizedString, 24) K(LocalizedAsset, 25)

/* JageFieldDesc.flags */
#define JAGE_FIELD_HAS_MIN 1u
#define JAGE_FIELD_HAS_MAX 2u
#define JAGE_FIELD_REPLICATED 4u
#define JAGE_FIELD_PREDICTED 8u
#define JAGE_FIELD_HIDDEN 16u
#define JAGE_FIELD_READ_ONLY 32u
#define JAGE_FIELD_INTERPOLATED 64u
#define JAGE_FIELD_OWNER_ONLY 128u
#define JAGE_FIELD_NON_OWNER_ONLY 256u
#define JAGE_FIELD_NOT_SENT 512u
#define JAGE_FIELD_NOT_SAVED 1024u      /* a component's field no save record holds (manual 33, "Save records and schema migration") */
/* JageFieldDesc.quant_bits of a hint in steps of quant_min over any value (schema::Quantisation::kStep) */
#define JAGE_QUANT_STEP 65534u
/* JageTypeDesc.flags */
#define JAGE_TYPE_COMPONENT 1u
#define JAGE_TYPE_ENUM 2u
#define JAGE_TYPE_EVENT 4u
#define JAGE_TYPE_ENABLEABLE 8u         /* a component with a per-row enable bit (manual 06, "Enableable components") */
#define JAGE_TYPE_NOT_SAVED 16u         /* a component no save record holds (manual 33) */
#define JAGE_TYPE_ADMISSION 32u         /* a client-to-server event its sender's open admission does not hold (manual 27, "Events and RPCs") */
#define JAGE_TYPE_CARRY_ON_HANDOVER 64u /* a component that goes from zone to zone beside the record, and into no save (manual 33) */
#define JAGE_TYPE_TELEMETRY 128u        /* a versioned telemetry event payload (manual 51) */
#define JAGE_TYPE_TELEMETRY_CRASH 256u  /* telemetry event gated by crash-report consent instead of usage consent */
/* JageSystemDesc.group */
#define JAGE_GROUP_SIMULATION 0u
#define JAGE_GROUP_LATE_SIMULATION 1u
#define JAGE_GROUP_PRESENTATION 2u
#define JAGE_GROUP_INPUT 3u
#define JAGE_GROUP_PREDICTED 4u
/* diag_emit severities (jage::core::Severity) */
#define JAGE_SEVERITY_TRACE 0
#define JAGE_SEVERITY_INFO 1
#define JAGE_SEVERITY_WARNING 2
#define JAGE_SEVERITY_ERROR 3
/* JageControlFn operations, engine to managed runtime */
#define JAGE_CONTROL_FRAME_END 1u        /* arg: the host frame's dt, the bits of a float in seconds; the runtime reports with managed_report */
#define JAGE_CONTROL_PLAY_BEGIN 2u       /* SustainedLowLatency for the play session */
#define JAGE_CONTROL_PLAY_END 3u
#define JAGE_CONTROL_NO_GC_BEGIN 4u      /* arg: bytes; returns 1 when the no-GC region started */
#define JAGE_CONTROL_NO_GC_END 5u
#define JAGE_CONTROL_COLLECT 6u          /* a full blocking collection, returns the managed heap bytes after it */
#define JAGE_CONTROL_HEAP_BYTES 7u
#define JAGE_CONTROL_UNLOAD 8u           /* releases every handle to the unit's systems before its context unloads */
#define JAGE_CONTROL_GC_SERVER 9u        /* 1 under server GC */
#define JAGE_CONTROL_GC_LIMIT 10u        /* the bytes the GC may use: the hard limit when one is set */
#define JAGE_CONTROL_QUIT_FRAME 11u      /* the end's frame step out of its frame: answers a close the game may refuse, raises Ending once the end is decided */
#define JAGE_CONTROL_WORLD_END 12u      /* arg: world pointer; discard managed continuations before the world is destroyed */
#define JAGE_CONTROL_SUSPEND_FRAME 13u   /* raises what is due of Application.Suspending (in the host's suspend handler) and Resumed (at the frame start after it) */
#define JAGE_CONTROL_SYSTEM_RELEASE 14u  /* arg: user handle of a removed system; runs OnDestroy and frees its GCHandle once removal applies */
#define JAGE_CONTROL_RENDER_RESET 15u    /* the run boundary: the runtime drops its tables of script meshes, textures, materials and volume profiles */
#define JAGE_CONTROL_FRAME_START 16u     /* runs handlers queued for the start of the frame when the last FRAME_END returned bit 0 */
#define JAGE_CONTROL_RENDER_ADOPT 17u    /* the calling thread takes over the live render objects: after joining a loader, or before a second start in the process loads */
#define JAGE_CONTROL_HEAP_COMMITTED 18u  /* the bytes the GC holds from the system: the last collection's commitment, at least the heap's own */
#define JAGE_CONTROL_DEBUGGER 19u        /* 1 while a debugger of managed code is attached to the process */

/* particles_emit flags and particles_control operations (manual chapter 31, "C# surface") */
#define JAGE_EMIT_POSITION 1u
#define JAGE_EMIT_VELOCITY 2u
#define JAGE_EMIT_SIZE 4u
#define JAGE_EMIT_LIFETIME 8u
#define JAGE_EMIT_COLOR 16u
#define JAGE_EMIT_ROTATION 32u
#define JAGE_EMIT_SHAPE 64u
#define JAGE_EMIT_BURST 128u    /* the emitter's bursts instead of count particles, scaled by values 13 (speed) and 14 (size); with JAGE_EMIT_POSITION at values 0 to 2, +y turned onto the normal in 3 to 5, its children's too */
#define JAGE_EMIT_CHILDREN 256u /* with JAGE_EMIT_BURST: its child emitters' bursts too */
#define JAGE_PARTICLES_PLAY 0u
#define JAGE_PARTICLES_STOP 1u
#define JAGE_PARTICLES_STOP_CLEAR 2u
#define JAGE_PARTICLES_CLEAR 3u
#define JAGE_PARTICLES_PAUSE 4u
#define JAGE_PARTICLES_SIMULATE_RESTART 5u
#define JAGE_PARTICLES_SIMULATE_ON 6u
/* the world's collision decals (manual chapter 31, "Collision decals"): the entity is not read; COUNT returns the decals alive */
#define JAGE_PARTICLES_DECALS_OFF 7u
#define JAGE_PARTICLES_DECALS_ON 8u
#define JAGE_PARTICLES_DECALS_CLEAR 9u
#define JAGE_PARTICLES_DECALS_COUNT 10u

/* Engine services (manual chapter 22, "Engine services"): service_available families */
#define JAGE_SERVICE_UI 1u
#define JAGE_SERVICE_INPUT 2u
#define JAGE_SERVICE_APP 3u
#define JAGE_SERVICE_SCENES 4u
#define JAGE_SERVICE_ASSETS 5u
#define JAGE_SERVICE_RENDER 6u
/* JageUiEvent.kind; ui_element_listen takes a mask of (1 << kind) */
#define JAGE_UI_CLICK 1u
#define JAGE_UI_CHANGE 2u
#define JAGE_UI_FOCUS 3u
#define JAGE_UI_BLUR 4u
#define JAGE_UI_ENTER 5u
#define JAGE_UI_LEAVE 6u
#define JAGE_UI_POINTER_DOWN 7u
#define JAGE_UI_POINTER_UP 8u
#define JAGE_UI_POINTER_MOVE 9u
#define JAGE_UI_WHEEL 10u
#define JAGE_UI_TEXT 11u                 /* a text field's text changed */
#define JAGE_UI_PAINT 12u                /* draw_list and the content rect: ui_paint_* draw into it */
#define JAGE_UI_RELEASED 13u             /* the element is gone (its tree went); user is its last user value */
#define JAGE_UI_SUBMIT 14u               /* a navigation submit (Enter, Space) in the bubble phase; its default clicks a button */
#define JAGE_UI_NAVIGATION_MOVE 15u      /* a navigation move (arrow keys) in the bubble phase: button the JAGE_NAV_* direction */
#define JAGE_UI_GEOMETRY 16u             /* the layout rect changed: rect_* the new one, x, y, panel_x, panel_y the old x, y, width, height */
#define JAGE_UI_SUBMIT_TRICKLE 17u       /* SUBMIT in the trickle-down phase, root to target */
#define JAGE_UI_NAVIGATION_MOVE_TRICKLE 18u /* NAVIGATION_MOVE in the trickle-down phase, root to target */
#define JAGE_UI_CONFIRM 19u              /* a number field accepted its value */
#define JAGE_UI_KEY_DOWN 20u
#define JAGE_UI_KEY_UP 21u
#define JAGE_UI_POINTER_CANCEL 22u
#define JAGE_UI_BIND_ROW 23u
#define JAGE_UI_CANCEL 24u               /* a navigation cancel (Escape, a gamepad's back) in the bubble phase; it has no default */
#define JAGE_UI_CANCEL_TRICKLE 25u       /* CANCEL in the trickle-down phase, root to target */
#define JAGE_UI_POINTER_CAPTURE_OUT 26u
#define JAGE_UI_ATTACH_TO_PANEL 27u
#define JAGE_UI_DETACH_FROM_PANEL 28u
#define JAGE_UI_CUSTOM_STYLE_RESOLVED 29u
#define JAGE_UI_TRICKLE_DOWN 65536u
/* JageUiPanel.scale_with_screen: the panel's scale mode */
#define JAGE_UI_SCALE_CONSTANT_PIXEL_SIZE 0u
#define JAGE_UI_SCALE_WITH_SCREEN_SIZE 1u
#define JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE 2u /* layout units are the platform's points: a 44 point key is 44 dp on Android */
#define JAGE_UI_SCALE_WITH_SCREEN_SHRINK 3u     /* ScaleWithScreenSize with screen_match_mode shrink: min(width ratio, height ratio) */
#define JAGE_UI_SCALE_WITH_SCREEN_EXPAND 4u     /* ScaleWithScreenSize with screen_match_mode expand: max(width ratio, height ratio) */
/* JageUiEvent.stop of navigation events: set by a handler, PREVENT_DEFAULT also comes in set once an earlier handler prevented */
#define JAGE_UI_STOP_PROPAGATION 1u
#define JAGE_UI_PREVENT_DEFAULT 2u
/* the answer of ui_element_inline_style and ui_element_attribute (and their snapshots) for a released element: every ui_element_* call on a
   handle that is not alive reports one script-ui error per call name, returns its failure value (0, empty) and changes nothing */
#define JAGE_UI_RELEASED_ELEMENT 0xFFFFFFFEu
/* navigation directions (JageUiEvent.button, ui_element_navigate) */
#define JAGE_NAV_NONE 0u
#define JAGE_NAV_LEFT 1u
#define JAGE_NAV_UP 2u
#define JAGE_NAV_RIGHT 3u
#define JAGE_NAV_DOWN 4u
/* ui_element_state and ui_element_set_state */
#define JAGE_UI_STATE_ENABLED 1u
#define JAGE_UI_STATE_FOCUSABLE 2u
#define JAGE_UI_STATE_PICKING 3u
#define JAGE_UI_STATE_CHECKED 4u
#define JAGE_UI_STATE_ENABLED_IN_TREE 5u /* read only: enabled with every ancestor */
#define JAGE_UI_STATE_HOVERED 6u         /* read only */
#define JAGE_UI_STATE_FOCUSED 7u         /* read only */
#define JAGE_UI_STATE_VISIBLE 8u         /* read only: displayed with every ancestor */
/* JageUiEvent.modifiers, input modifiers */
#define JAGE_MOD_SHIFT 1u
#define JAGE_MOD_CONTROL 2u
#define JAGE_MOD_ALT 4u
#define JAGE_MOD_SUPER 8u
#define JAGE_MOD_TOUCH 16u  /* a pointer event of a finger or pen: it drags a scroll view's content */
/* ui_paint_path flags */
#define JAGE_PAINT_CLOSED 1u
#define JAGE_PAINT_FILL 2u
/* ui_paint_vector: flags, path commands (an op, then its operands) and the stroke's join and cap */
#define JAGE_VECTOR_FILL 1u
#define JAGE_VECTOR_STROKE 2u
#define JAGE_VECTOR_EVEN_ODD 4u          /* a fill by the even-odd rule; non-zero without it */
#define JAGE_VECTOR_OP_MOVE 1u           /* x y */
#define JAGE_VECTOR_OP_LINE 2u           /* x y */
#define JAGE_VECTOR_OP_QUAD 3u           /* cx cy x y */
#define JAGE_VECTOR_OP_CUBIC 4u          /* c1x c1y c2x c2y x y */
#define JAGE_VECTOR_OP_ARC 5u            /* cx cy radius start end (radians) counter_clockwise (0 or 1) */
#define JAGE_VECTOR_OP_ARC_TO 6u         /* x1 y1 x2 y2 radius */
#define JAGE_VECTOR_OP_CLOSE 7u
#define JAGE_VECTOR_JOIN_MITER 0u
#define JAGE_VECTOR_JOIN_ROUND 1u
#define JAGE_VECTOR_JOIN_BEVEL 2u
#define JAGE_VECTOR_CAP_BUTT 0u
#define JAGE_VECTOR_CAP_ROUND 1u
#define JAGE_VECTOR_CAP_SQUARE 2u
/* kv_commit operation kinds */
#define JAGE_KV_SET 1u
#define JAGE_KV_DELETE 2u                 /* its value length is 0 */
/* input_key and input_mouse_button queries */
#define JAGE_INPUT_DOWN 0u
#define JAGE_INPUT_PRESSED 1u            /* went down in the current input frame */
#define JAGE_INPUT_RELEASED 2u           /* went up in the current input frame */
#define JAGE_INPUT_TEXT_ENTRY 3u         /* input_key with key 0: 1 while a screen panel takes what is typed */
#define JAGE_TOUCH_HELD_BY_UI 1u         /* JageTouchState.flags: a screen panel claimed or captured the contact (manual 13) */
#define JAGE_TOUCH_ERASER 2u             /* JageTouchState.flags: pen contact using the eraser end */
#define JAGE_TOUCH_BARREL 4u             /* JageTouchState.flags: pen barrel side button held */
#define JAGE_TOUCH_UPPER 16u             /* JageTouchState.flags: second pen side button held */
#define JAGE_TOUCH_TAP 8u                /* JageTouchState.flags, input_primary_touch only: the primary touch lifted in this frame as a tap */
/* JageUiEvent.pointer_type and JageTouchState.pointer_type (matches platform::PointerKind and ui::PointerType) */
#define JAGE_POINTER_MOUSE 0u
#define JAGE_POINTER_TOUCH 1u
#define JAGE_POINTER_PEN 2u
/* JageUiEvent.pointer_flags */
#define JAGE_POINTER_ERASER 1u           /* pen hover or contact using the eraser end */
#define JAGE_POINTER_BARREL 2u           /* pen barrel side button is held */
#define JAGE_POINTER_UPPER 4u            /* second pen side button is held */
/* JagePenState.flags, pressed, released */
#define JAGE_PEN_IN_RANGE 1u             /* pen is in hover or contact range */
#define JAGE_PEN_TIP 2u                  /* pen primary tip is in contact */
#define JAGE_PEN_ERASER 4u               /* pen eraser end is in contact */
#define JAGE_PEN_INVERTED 8u             /* pen eraser end is facing the screen (hover or contact) */
#define JAGE_PEN_BARREL 16u              /* pen barrel side button is held */
#define JAGE_PEN_UPPER 32u               /* second pen side button is held */
/* input_set_cursor: how the window holds the pointer */
#define JAGE_CURSOR_NONE 0u
#define JAGE_CURSOR_LOCKED 1u            /* hidden and pinned: the pointer's motion is relative */
#define JAGE_CURSOR_CONFINED 2u          /* kept inside the window */
/* input_frame_presses */
#define JAGE_PRESS_KEY 0u
#define JAGE_PRESS_NATIVE_KEY 1u
#define JAGE_PRESS_MOUSE_BUTTON 2u
#define JAGE_PRESS_PAD_BUTTON 3u
/* input_set_gate */
#define JAGE_INPUT_GATE_KEYS 1u          /* key and text input does not reach the screen panels */
#define JAGE_INPUT_GATE_MOUSE_BUTTONS 2u /* mouse button and wheel events do not reach them; moves and touches still do */
/* input device classes (manual 04, "Device classes") */
#define JAGE_DEVICE_CLASS_NONE 0u
#define JAGE_DEVICE_CLASS_KEYBOARD_MOUSE 1u
#define JAGE_DEVICE_CLASS_TOUCH 2u
#define JAGE_DEVICE_CLASS_GAMEPAD_GENERIC 3u
#define JAGE_DEVICE_CLASS_GAMEPAD_LETTERS 4u
#define JAGE_DEVICE_CLASS_GAMEPAD_SHAPES 5u
#define JAGE_DEVICE_CLASS_GAMEPAD_LETTERS_MIRRORED 6u
#define JAGE_DEVICE_CLASS_HANDHELD 7u
#define JAGE_DEVICE_CLASS_PLATFORM_OWN 8u
#define JAGE_GAMEPAD_SOURCE_NONE 0u
#define JAGE_GAMEPAD_SOURCE_SYSTEM 1u
#define JAGE_GAMEPAD_SOURCE_TABLE 2u
#define JAGE_GAMEPAD_SOURCE_STORE 3u
#define JAGE_GAMEPAD_SOURCE_INJECTED 4u
#define JAGE_DEVICE_ACTIVE_CLASS 0u
#define JAGE_DEVICE_DETECTED_CLASS 1u
#define JAGE_DEVICE_PINNED_CLASS 2u
#define JAGE_DEVICE_ACTIVE_GAMEPAD 3u
#define JAGE_DEVICE_EPOCH 4u
#define JAGE_DEVICE_POST_LOAD_CLASS 5u
#define JAGE_DEVICE_KEY_LABEL_EPOCH 6u
/* Input glyph id ranges (ui::GlyphId, manual 13, "Input glyphs") */
#define JAGE_GLYPH_NONE 0u
#define JAGE_GLYPH_KEY_FIRST 1u
#define JAGE_GLYPH_MOUSE_LEFT 256u
#define JAGE_GLYPH_MOUSE_RIGHT 257u
#define JAGE_GLYPH_MOUSE_MIDDLE 258u
#define JAGE_GLYPH_MOUSE_BACK 259u
#define JAGE_GLYPH_MOUSE_FORWARD 260u
#define JAGE_GLYPH_MOUSE_MOVE 261u
#define JAGE_GLYPH_MOUSE_MOVE_X 262u
#define JAGE_GLYPH_MOUSE_MOVE_Y 263u
#define JAGE_GLYPH_MOUSE_WHEEL 264u
#define JAGE_GLYPH_MOUSE_WHEEL_X 265u
#define JAGE_GLYPH_PAD_SOUTH 512u
#define JAGE_GLYPH_PAD_EAST 513u
#define JAGE_GLYPH_PAD_WEST 514u
#define JAGE_GLYPH_PAD_NORTH 515u
#define JAGE_GLYPH_PAD_LEFT_SHOULDER 516u
#define JAGE_GLYPH_PAD_RIGHT_SHOULDER 517u
#define JAGE_GLYPH_PAD_BACK 518u
#define JAGE_GLYPH_PAD_START 519u
#define JAGE_GLYPH_PAD_GUIDE 520u
#define JAGE_GLYPH_PAD_LEFT_STICK_PRESS 521u
#define JAGE_GLYPH_PAD_RIGHT_STICK_PRESS 522u
#define JAGE_GLYPH_PAD_DPAD_UP 523u
#define JAGE_GLYPH_PAD_DPAD_RIGHT 524u
#define JAGE_GLYPH_PAD_DPAD_DOWN 525u
#define JAGE_GLYPH_PAD_DPAD_LEFT 526u
#define JAGE_GLYPH_PAD_DPAD 527u
#define JAGE_GLYPH_PAD_DPAD_X 528u
#define JAGE_GLYPH_PAD_DPAD_Y 529u
#define JAGE_GLYPH_PAD_LEFT_TRIGGER 530u
#define JAGE_GLYPH_PAD_RIGHT_TRIGGER 531u
#define JAGE_GLYPH_PAD_LEFT_STICK 532u
#define JAGE_GLYPH_PAD_LEFT_STICK_X 533u
#define JAGE_GLYPH_PAD_LEFT_STICK_Y 534u
#define JAGE_GLYPH_PAD_LEFT_STICK_UP 535u
#define JAGE_GLYPH_PAD_LEFT_STICK_DOWN 536u
#define JAGE_GLYPH_PAD_LEFT_STICK_LEFT 537u
#define JAGE_GLYPH_PAD_LEFT_STICK_RIGHT 538u
#define JAGE_GLYPH_PAD_RIGHT_STICK 539u
#define JAGE_GLYPH_PAD_RIGHT_STICK_X 540u
#define JAGE_GLYPH_PAD_RIGHT_STICK_Y 541u
#define JAGE_GLYPH_PAD_RIGHT_STICK_UP 542u
#define JAGE_GLYPH_PAD_RIGHT_STICK_DOWN 543u
#define JAGE_GLYPH_PAD_RIGHT_STICK_LEFT 544u
#define JAGE_GLYPH_PAD_RIGHT_STICK_RIGHT 545u
#define JAGE_GLYPH_TOUCH_TAP 768u
#define JAGE_GLYPH_TOUCH_HOLD 769u
#define JAGE_GLYPH_TOUCH_DRAG 770u
#define JAGE_GLYPH_NATIVE_KEY_FIRST 1024u
#define JAGE_GLYPH_COUNT 1088u
/* app_get and app_set */
#define JAGE_APP_TARGET_FRAME_RATE 1u
#define JAGE_APP_VSYNC_COUNT 2u
#define JAGE_APP_BATCH_MODE 3u
#define JAGE_APP_EDITOR 4u               /* 1 inside the editor (its play mode included) */
#define JAGE_APP_PLAYING 5u              /* 1 while a game runs: play mode, a player, a script run */
#define JAGE_APP_SCREEN_WIDTH 6u         /* the host's window in pixels; headless the size the project asks for */
#define JAGE_APP_SCREEN_HEIGHT 7u
#define JAGE_APP_PROCESSOR_COUNT 8u
#define JAGE_APP_MEMORY_MB 9u
#define JAGE_APP_DEBUG_BUILD 10u        /* 1 in a development run (the editor, jage play, a development build) or a debug engine build */
#define JAGE_APP_LOD_BIAS_PERCENT 11u    /* the renderer's LOD bias times 100 */
#define JAGE_APP_GRAPHICS_MEMORY_MB 12u
#define JAGE_APP_FOCUSED 13u             /* 1 while the host's window has the keyboard focus */
#define JAGE_APP_WINDOW_MODE 14u         /* the host window's mode: 0 windowed, 1 maximised, 2 borderless full screen, 3 exclusive */
#define JAGE_APP_WATER_WEATHER_TIER 15u  /* the water and weather tier: 0 the host's settings, 1 Low, 2 Medium, 3 High */
#define JAGE_APP_QUIT_STATE 16u          /* the game's end: 0 running, 1 asked (a close or system quit waits for CloseRequested), 2 ending (decided: Ending is due), 3 raised (Ending ran: the host ends); set: 1 to 0 or 2, 2 to 3 */
#define JAGE_APP_QUIT_REASON 17u         /* what asked: 0 none, 1 Application.Quit, 2 the window's close button, 3 the system's quit, 4 a logoff or shutdown, 5 a termination signal, 6 the editor's play mode ended */
#define JAGE_APP_QUIT_WATCH 18u          /* set by the managed side: bit 0 a CloseRequested handler exists, bit 1 an Ending handler exists */
#define JAGE_APP_QUIT_GRACE_MS 19u       /* the milliseconds Ending's handlers have once the end is decided; past them a standalone host ends the process with exit code 4 (0 is unbounded, and the editor's play mode has no bound) */
#define JAGE_APP_KEEP_SCREEN_ON 20u      /* 1 while the display is kept lit (player.keep_screen_on); set 1 or 0; get -1 where the platform has no such switch */
#define JAGE_APP_SAFE_AREA_LEFT 21u      /* the safe area's inset from the window's left edge in pixels (iOS: the view's safeAreaInsets); 0 where nothing covers the window */
#define JAGE_APP_SAFE_AREA_TOP 22u
#define JAGE_APP_SAFE_AREA_RIGHT 23u
#define JAGE_APP_SAFE_AREA_BOTTOM 24u
#define JAGE_APP_SCREEN_ORIENTATION 25u  /* the interface's orientation: 0 unknown (the desktop), 1 portrait, 2 portrait upside down, 3 landscape left, 4 landscape right */
#define JAGE_APP_FREEZE_CULLING 26u      /* 1 while the frame camera's culls and LOD picks stay where it stood when set (manual 15, "Frozen culling"); set 1 or 0 */
#define JAGE_APP_BACK_DEFAULT 27u        /* 1 while a Back no consumer took runs the platform's default (player.back_default, manual 04 "Back"); set 1 or 0 */
#define JAGE_APP_GRAPHICS_VENDOR_ID 28u  /* PCI/adapter vendor id (D3D12 VendorId, Vulkan vendorID; 0 on Metal, GLES and Null) */
#define JAGE_APP_GRAPHICS_DEVICE_ID 29u  /* PCI/adapter device id (D3D12 DeviceId, Vulkan deviceID; 0 on Metal, GLES and Null) */
#define JAGE_APP_PROFILER_ATTACH 30u     /* set 1 to attach a profiler consumer (GPU frame times and profiler rings), 0 to detach; get returns active consumer count */
#define JAGE_APP_GPU_FRAME_NS 31u        /* newest resolved GPU frame span in ns when bound and collecting, 0 when off, -1 when no host is bound */
#define JAGE_APP_CPU_BUSY_NS 32u         /* newest main-thread busy time per frame in ns without GPU or presentation waits, -1 before a frame ran */
#define JAGE_APP_FRAME_NS 33u            /* newest host frame interval in ns, -1 before a frame ran */
#define JAGE_APP_STARTUP_READY 34u       /* 1 once the first game frame has recorded startup timings and compile counts, 0 before */
#define JAGE_APP_STARTUP_FIRST_FRAME_NS 35u      /* nanoseconds from process start to first_game_frame */
#define JAGE_APP_STARTUP_FIRST_PIXEL_NS 36u      /* nanoseconds from process start to first pixel (window_shown / first_frame_presented; 0 headless) */
#define JAGE_APP_STARTUP_SHADERS_SOURCE 37u      /* shader objects compiled from source before first_game_frame */
#define JAGE_APP_STARTUP_SHADERS_LIBRARY 38u     /* shader objects loaded from precompiled library before first_game_frame */
#define JAGE_APP_STARTUP_PIPELINES 39u           /* pipelines built before first_game_frame */
#define JAGE_APP_STARTUP_SHADER_NS 40u           /* nanoseconds spent creating shader objects before first_game_frame */
#define JAGE_APP_STARTUP_PIPELINE_NS 41u         /* nanoseconds spent building pipelines before first_game_frame */
#define JAGE_APP_STARTUP_REPLAY_NS 42u           /* nanoseconds spent replaying the pipeline list (updated when jage-pipelines finishes) */
#define JAGE_APP_STARTUP_REPLAYED_PIPELINES 43u  /* pipelines replayed from the pipeline list (updated when jage-pipelines finishes) */
#define JAGE_APP_STARTUP_PIPELINE_HITS 44u       /* pipeline archive hits (updated when jage-pipelines finishes) */
#define JAGE_APP_STARTUP_PIPELINE_MISSES 45u     /* pipeline archive misses (updated when jage-pipelines finishes) */
#define JAGE_APP_RENDER_THREAD_NS 46u            /* newest render-graph execute time in ns, -1 before a frame ran */
#define JAGE_APP_STARTUP_REPLAY_IN_PLAY 47u      /* 1 when a shipped wall-clock player replays its pipeline list beside play (jage-pipelines), 0 otherwise */
#define JAGE_APP_STARTUP_REPLAY_DONE 48u         /* 1 once pipeline replay has finished or when no replay runs beside play, 0 until pipelines_replayed */
#define JAGE_APP_START_POSE 49u          /* 1 when the host says where the play begins (the editor's play.from_view), 0 otherwise; the eight below are the bits of a double each */
#define JAGE_APP_START_X 50u            /* metres in the world */
#define JAGE_APP_START_Y 51u            /* metres in the world */
#define JAGE_APP_START_Z 52u            /* metres in the world */
#define JAGE_APP_START_ROTATION_X 53u   /* the rotation */
#define JAGE_APP_START_ROTATION_Y 54u   /* the rotation */
#define JAGE_APP_START_ROTATION_Z 55u   /* the rotation */
#define JAGE_APP_START_ROTATION_W 56u   /* the rotation */
#define JAGE_APP_START_FOV 57u          /* degrees, vertical */
#define JAGE_APP_START_GROUND 58u       /* 1 when ground lies below the start pose; known from the first update */
#define JAGE_APP_START_GROUND_X 59u     /* metres in the world */
#define JAGE_APP_START_GROUND_Y 60u     /* metres in the world */
#define JAGE_APP_START_GROUND_Z 61u     /* metres in the world */
#define JAGE_APP_START_YAW 62u          /* radians: 0 looks along -z and it grows towards +x */
#define JAGE_APP_WORLD_LOADING 63u               /* the streamed world: 0 in, 1 starting, 2 held for ground that is late */
#define JAGE_APP_WORLD_LOAD_PERMILLE 64u         /* the share of a starting world's first rings that is in */
#define JAGE_APP_WAITS_FOR_GROUND 65u            /* 1 while the simulation, or a joined world's prediction, stands until the ground under a body is in */
#define JAGE_APP_PROFILER_RECORD 66u     /* get recording active, set 1 to begin a manual recording or 0 to finish it */
#define JAGE_APP_PROFILER_LOST 67u       /* dropped profiler records */
#define JAGE_APP_SERVER 68u                      /* 1 in a dedicated server's process: jage serve, a built player's --server, a server build */
#define JAGE_APP_HEADLESS 69u                    /* 1 when running without a graphics device (--headless or --server), 0 otherwise */
#define JAGE_APP_OFFSCREEN 70u                   /* 1 when rendering offscreen without a window (--offscreen), 0 otherwise */
#define JAGE_APP_IN_START_GATE 71u               /* 1 while a [assembly: Jage.StartGate] BeforeWindow() call runs before any window opens, 0 otherwise */
#define JAGE_APP_HOSTED 72u                      /* 1 when the window lives in a view another program handed over (a screensaver), 0 otherwise */
#define JAGE_APP_ON_BATTERY 73u                  /* 1 when the machine runs on its battery, 0 on mains or where the system does not say */
#define JAGE_APP_STORE_OVERLAY 74u               /* 1 blocks game input while a store overlay is open, 0 releases it */
#define JAGE_APP_STORE_CAPABILITIES 75u          /* the capabilities reported by the store provider */
#define JAGE_APP_LOADING_SCREEN_MS 76u           /* show the project loading screen for at most this many ms, -1 ends it */
#define JAGE_APP_COVER_MS 77u                    /* the game covers its own picture for at most this many ms, -1 ends it */
#define JAGE_APP_ASYNC_COPY 82u                  /* copies have a queue apart from graphics */
#define JAGE_APP_LONG_FRAMES 81u                 /* a long-frame recording is active */
#define JAGE_APP_LATE_INPUT 80u                 /* request late input on a fixed-rate display (manual 26, "Late input"), set 1 or 0 */
#define JAGE_APP_LIGHTING_SETTLED 78u            /* 1 when the light around the last camera is ready or off */
#define JAGE_APP_WAIT_FOR_LIGHTING 79u           /* hold a covered release for at most 0 to 900 frames */
/* app_text */
#define JAGE_APP_DATA_PATH 1u
#define JAGE_APP_PERSISTENT_PATH 2u
#define JAGE_APP_CACHE_PATH 3u
#define JAGE_APP_NAME 4u
#define JAGE_APP_VERSION 5u              /* the game's version (project.json or manifest), else kDefaultProductVersion ("1.0") */
#define JAGE_APP_ENGINE_VERSION 6u
#define JAGE_APP_PLATFORM 7u             /* the adapter's platform name */
#define JAGE_APP_PROCESSOR 8u
#define JAGE_APP_DEVICE_MODEL 9u
#define JAGE_APP_GRAPHICS_DEVICE 10u
#define JAGE_APP_GRAPHICS_API 11u
#define JAGE_APP_DEVICE_NAME 12u         /* the computer's network name, platform::host_name() */
#define JAGE_APP_GRAPHICS_DRIVER_VERSION 13u  /* graphics driver/system version (D3D12 UMD, Vulkan driverInfo+driverVersion, Metal OS build, GLES GL_VERSION) */
#define JAGE_APP_STOREFRONT 14u  /* the selected storefront name */
#define JAGE_APP_STORE_SETTINGS 15u  /* public settings of the selected store as JSON */
#define JAGE_APP_FIRST_START 16u  /* the first start check of this run as JSON, empty if none */
/* scene_state */
#define JAGE_SCENE_NONE 0u
#define JAGE_SCENE_LOADING 1u
#define JAGE_SCENE_LOADED 2u
#define JAGE_SCENE_FAILED 3u
#define JAGE_SCENE_READY 4u
#define JAGE_SCENE_UNLOADING 5u
#define JAGE_SCENE_EVENT_LOADED 1u
#define JAGE_SCENE_EVENT_UNLOADED 2u
#define JAGE_SCENE_EVENT_ACTIVE_CHANGED 3u
/* capture_* results (manual 26, "Photos and recordings") */
#define JAGE_CAPTURE_OK 0u
#define JAGE_CAPTURE_BUSY 1u              /* a photo waits, or a recording runs or is starting */
#define JAGE_CAPTURE_IDLE 2u              /* no recording to stop */
#define JAGE_CAPTURE_NO_ENCODER 3u        /* the platform has no video encoder */
#define JAGE_CAPTURE_BAD_REQUEST 4u       /* an empty or unsafe name, a size or rate out of range */
#define JAGE_CAPTURE_FILE_ERROR 5u
#define JAGE_CAPTURE_ENCODER_ERROR 6u
#define JAGE_CAPTURE_NO_DEVICE 7u
/* capture_event kinds */
#define JAGE_CAPTURE_PHOTO_WRITTEN 1u
#define JAGE_CAPTURE_PHOTO_FAILED 2u
#define JAGE_CAPTURE_RECORDING_STARTED 3u
#define JAGE_CAPTURE_RECORDING_FINISHED 4u
#define JAGE_CAPTURE_RECORDING_FAILED 5u
/* share_* (manual 04, "Gallery and share sheet") */
#define JAGE_SHARE_OK 0
#define JAGE_SHARE_NOT_SUPPORTED 1
#define JAGE_SHARE_BUSY 2
#define JAGE_SHARE_INVALID_REQUEST 3
#define JAGE_SHARE_NO_FILE 4
#define JAGE_SHARE_SAVED 0u
#define JAGE_SHARE_SHARED 1u
#define JAGE_SHARE_DISMISSED 2u
#define JAGE_SHARE_DENIED 3u
#define JAGE_SHARE_FAILED 4u
#define JAGE_SHARE_GALLERY 1u            /* share_state bits */
#define JAGE_SHARE_SHEET 2u
#define JAGE_SHARE_OPEN 4u
#define JAGE_SHARE_ALBUM 8u
#define JAGE_SHARE_TEXT_BACKEND 0u
#define JAGE_SHARE_TEXT_REASON 1u
#define JAGE_SHARE_TEXT_ALBUM_REASON 2u   /* why a save may not name an album */
#define JAGE_SHARE_TEXT_ALBUM_SKIPPED 3u  /* the event share_event took last: why its item went in without the album named */
#define JAGE_SHARE_NULL_CONFIGURE 0u     /* arg: JAGE_SHARE_NULL_* bits, the save outcome << 8, the sheet outcome << 16; text: the reason */
#define JAGE_SHARE_NULL_COMPLETE 1u      /* arg: the outcome; text: the detail */
#define JAGE_SHARE_NULL_ALBUM_SKIP 2u    /* amends the last configure; text: why a save naming an album goes in without it, empty: it goes in */
#define JAGE_SHARE_NULL_GALLERY 1u
#define JAGE_SHARE_NULL_SHEET 2u
#define JAGE_SHARE_NULL_HOLD 4u
#define JAGE_SHARE_NULL_ALBUM 8u
/* haptics_* (manual 04, "Device haptics") */
#define JAGE_HAPTICS_OK 0
#define JAGE_HAPTICS_NOT_SUPPORTED 1
#define JAGE_HAPTICS_OFF 2
#define JAGE_HAPTICS_INVALID_REQUEST 3
#define JAGE_HAPTICS_IMPACT 0u
#define JAGE_HAPTICS_SELECTION 1u
#define JAGE_HAPTICS_NOTIFICATION 2u
#define JAGE_HAPTICS_VIBRATE 3u
#define JAGE_HAPTICS_AVAILABLE 1u        /* haptics_state bits */
#define JAGE_HAPTICS_SETTING_OFF 2u
#define JAGE_HAPTICS_TEXT_BACKEND 0u
#define JAGE_HAPTICS_TEXT_REASON 1u
#define JAGE_HAPTICS_NULL_AVAILABLE 1u   /* haptics_null flags */
#define JAGE_HAPTICS_NULL_OFF 2u
/* annotate_* (manual 26, "Development annotations") */
#define JAGE_ANNOTATE_OK 0u
#define JAGE_ANNOTATE_REFUSED 1u          /* release build, server profile, or compiled out */
#define JAGE_ANNOTATE_BUSY 2u             /* overlay already open or capture in flight */
#define JAGE_ANNOTATE_BAD_REQUEST 3u      /* invalid JSON, category, id or pin coordinates */
#define JAGE_ANNOTATE_IO_ERROR 4u         /* package failed to write */
#define JAGE_ANNOTATE_NO_DEVICE 5u        /* no graphics device for frame capture */
#define JAGE_ANNOTATE_FLAG_SHARE 1u       /* also write annotations/latest.json and copy package path to clipboard */
#define JAGE_ANNOTATE_EVENT_SAVED 1u
#define JAGE_ANNOTATE_EVENT_FAILED 2u
/* tts_* (manual 04, "Text to speech") */
#define JAGE_TTS_OK 0
#define JAGE_TTS_NOT_AVAILABLE 1
#define JAGE_TTS_NOT_READY 2
#define JAGE_TTS_INVALID_TEXT 3
#define JAGE_TTS_INVALID_PARAMETER 4
#define JAGE_TTS_NOT_SPEAKING 5
#define JAGE_TTS_STATE_UNAVAILABLE 0u
#define JAGE_TTS_STATE_STARTING 1u
#define JAGE_TTS_STATE_READY 2u
#define JAGE_TTS_PAUSE_IN_PLACE 0u
#define JAGE_TTS_PAUSE_AT_WORD 1u        /* speech continues from a word's start */
#define JAGE_TTS_INTERRUPT 1u            /* tts_speak: end what speaks and what is queued first */
#define JAGE_TTS_STOP 0u
#define JAGE_TTS_PAUSE 1u
#define JAGE_TTS_RESUME 2u
#define JAGE_TTS_TEXT_BACKEND 0u
#define JAGE_TTS_TEXT_REASON 1u
#define JAGE_TTS_TEXT_VOICES 2u
#define JAGE_TTS_EVENT_STARTED 0u
#define JAGE_TTS_EVENT_WORD 1u
#define JAGE_TTS_EVENT_PAUSED 2u
#define JAGE_TTS_EVENT_RESUMED 3u
#define JAGE_TTS_EVENT_FINISHED 4u
#define JAGE_TTS_EVENT_STOPPED 5u
#define JAGE_TTS_EVENT_FAILED 6u
#define JAGE_TTS_FAILURE_NONE 0u
#define JAGE_TTS_FAILURE_UNKNOWN_VOICE 1u
#define JAGE_TTS_FAILURE_UNKNOWN_LANGUAGE 2u
#define JAGE_TTS_FAILURE_UNAVAILABLE 3u
#define JAGE_TTS_FAILURE_SYSTEM 4u
#define JAGE_TTS_NULL_CONFIGURE 0u
#define JAGE_TTS_NULL_SET_READY 1u
#define JAGE_TTS_NULL_STEP 2u
#define JAGE_TTS_NULL_FAIL 3u
#define JAGE_TTS_NULL_SET_UNAVAILABLE 4u
#define JAGE_TTS_NULL_AVAILABLE 1u       /* configure bits */
#define JAGE_TTS_NULL_READY 2u
#define JAGE_TTS_NULL_STEPPED 4u
#define JAGE_TTS_NULL_PAUSE_AT_WORD 8u
/* asset_find kinds */
#define JAGE_ASSET_BY_ID 0u              /* 16 hex digits */
#define JAGE_ASSET_BY_LEGACY 1u          /* a legacy id: a Unity guid, an immutable source id */
#define JAGE_ASSET_BY_RESOURCE 2u        /* a Resources.Load key */
#define JAGE_ASSET_BY_PATH 3u            /* below assets/ */
/* mesh_set and mesh_get attributes */
#define JAGE_MESH_POSITIONS 0u           /* Vec3 */
#define JAGE_MESH_NORMALS 1u             /* Vec3 */
#define JAGE_MESH_TANGENTS 2u            /* Vec4 */
#define JAGE_MESH_COLORS 3u              /* Color */
#define JAGE_MESH_INDICES 4u             /* uint32 of a submesh */
#define JAGE_MESH_UV0 8u                 /* Vec2, channels UV0 + 0 .. 7 */
#define JAGE_MESH_UV4_0 16u              /* Vec4, channels UV4_0 + 0 .. 7: four components (channel 3: Lit/GroundSplat's weights) */
/* mesh_recalculate */
#define JAGE_MESH_BOUNDS 1u
#define JAGE_MESH_NORMALS_FROM_FACES 2u
#define JAGE_MESH_TANGENTS_FROM_UV 4u
/* JageTextureInfo.format and texture_create */
#define JAGE_TEXTURE_RGBA8 0u
#define JAGE_TEXTURE_RGBA_FLOAT 1u
#define JAGE_TEXTURE_RG8 2u
#define JAGE_TEXTURE_R8 3u
#define JAGE_TEXTURE_R16 4u
#define JAGE_TEXTURE_R16_FLOAT 5u
#define JAGE_TEXTURE_RG16_FLOAT 6u
/* JageTextureInfo.kind */
#define JAGE_TEXTURE_RUNTIME 1u
#define JAGE_TEXTURE_RENDER 2u
/* texture_pixels formats */
#define JAGE_PIXELS_COLOR32 0u           /* 4 bytes per texel */
#define JAGE_PIXELS_COLOR 1u             /* 4 floats per texel */
#define JAGE_PIXELS_RAW 2u               /* packed as JageTextureInfo.format */
/* JageTextureDrawOp.kind, .blend and .mask_channel */
#define JAGE_TEXTURE_DRAW_CLEAR 0u
#define JAGE_TEXTURE_DRAW_BRUSH 1u
#define JAGE_TEXTURE_DRAW_STAMP 2u
#define JAGE_TEXTURE_BLEND_ALPHA 0u
#define JAGE_TEXTURE_BLEND_ADDITIVE 1u
#define JAGE_TEXTURE_BLEND_ERASE 2u
#define JAGE_TEXTURE_BLEND_MAX 3u
#define JAGE_TEXTURE_BLEND_MULTIPLY 4u
#define JAGE_TEXTURE_BLEND_REPLACE 5u
#define JAGE_TEXTURE_BLEND_MIN 6u
#define JAGE_TEXTURE_MASK_ALPHA 0u
#define JAGE_TEXTURE_MASK_RED 1u
#define JAGE_TEXTURE_MASK_LUMA 2u
#define JAGE_TEXTURE_MASK_INVERTED_ALPHA 3u
#define JAGE_TEXTURE_MASK_INVERTED_RED 4u
/* material_set, material_get and renderer_property_block_set kinds */
#define JAGE_MATERIAL_FLOAT 0u
#define JAGE_MATERIAL_COLOR 1u
#define JAGE_MATERIAL_VECTOR 2u
#define JAGE_MATERIAL_TEXTURE 3u
/* camera_math operations; points are x, y, z, rays origin then direction */
#define JAGE_CAMERA_WORLD_TO_VIEWPORT 1u
#define JAGE_CAMERA_VIEWPORT_TO_WORLD 2u
#define JAGE_CAMERA_WORLD_TO_SCREEN 3u
#define JAGE_CAMERA_SCREEN_TO_WORLD 4u
#define JAGE_CAMERA_SCREEN_TO_RAY 5u
#define JAGE_CAMERA_VIEWPORT_TO_RAY 6u
#define JAGE_CAMERA_SCREEN_TO_VIEWPORT 7u
#define JAGE_CAMERA_VIEWPORT_TO_SCREEN 8u
#define JAGE_CAMERA_ASPECT 9u
#define JAGE_CAMERA_TARGET_SIZE 10u      /* out: width, height in pixels */

/* profile_value: what a name is read as */
#define JAGE_PROFILE_COUNTER 0u
#define JAGE_PROFILE_ZONE_NS 1u
#define JAGE_PROFILE_MEMORY 2u           /* bytes: "footprint", "footprint-peak" or "heap" of the process */

#define JAGE_ABI_STRUCT_JAVA_VALUE(F) F(uint32_t, type) F(uint32_t, count) F(uint64_t, bits) F(const void*, data)

/* One element of a script Buffer field: the self-describing header the engine allocates behind. */
#define JAGE_ABI_STRUCT_BUFFER(F) F(void*, data) F(uint32_t, count) F(uint32_t, capacity) F(uint32_t, element_size) F(uint32_t, element_align)
/* sim::Tick */
#define JAGE_ABI_STRUCT_TICK(F) F(uint64_t, step) F(uint64_t, cycle) F(uint32_t, period) F(uint32_t, reserved) F(double, dt) F(int64_t, dt_ns) F(int64_t, utc_ns) F(double, alpha) F(double, elapsed)
#define JAGE_ABI_STRUCT_FIELD_DESC(F)                                                                                       \
    F(const char*, name) F(const char*, doc) F(uint32_t, kind) F(uint32_t, offset) F(uint32_t, size) F(uint32_t, count)     \
    F(uint64_t, type) F(uint32_t, element) F(uint32_t, element_size) F(uint32_t, flags) F(uint32_t, quant_bits) F(double, min) F(double, max) F(double, quant_min) F(double, quant_max) \
    F(double, period) F(const char*, inspector)
#define JAGE_ABI_STRUCT_ENUM_ENTRY(F) F(const char*, name) F(int64_t, value)
#define JAGE_ABI_STRUCT_TYPE_DESC(F)                                                                                        \
    F(const char*, name) F(const char*, module) F(uint32_t, version) F(uint32_t, size) F(uint32_t, align) F(uint32_t, flags) \
    F(const JageFieldDesc*, fields) F(const JageEnumEntry*, entries) F(uint32_t, field_count) F(uint32_t, entry_count) F(const void*, defaults) \
    F(const char*, doc) F(uint32_t, route) F(uint32_t, reserved) F(const char*, inspector)
#define JAGE_ABI_STRUCT_QUERY_DESC(F)                                                                                       \
    F(const uint64_t*, all) F(const uint64_t*, none) F(const uint64_t*, any) F(uint32_t, all_count) F(uint32_t, none_count) \
    F(uint32_t, any_count) F(uint32_t, include_disabled)
/* query_create_filtered: the conditions beyond JageQueryDesc (manual 06, "Queries"); shared_types and shared_values are pairs */
#define JAGE_ABI_STRUCT_QUERY_FILTER(F)                                                                                     \
    F(const uint64_t*, disabled) F(const uint64_t*, present) F(const uint64_t*, shared_any) F(const uint64_t*, shared_types) \
    F(const uint64_t*, shared_values) F(uint32_t, disabled_count) F(uint32_t, present_count) F(uint32_t, shared_any_count) F(uint32_t, shared_count)
#define JAGE_ABI_STRUCT_SYSTEM_DESC(F)                                                                                      \
    F(const char*, name) F(uint32_t, group) F(uint32_t, hz) F(uint32_t, phase) F(int32_t, order) F(const JageQueryDesc*, query) \
    F(const uint64_t*, writes) F(const uint64_t*, reads) F(uint32_t, write_count) F(uint32_t, read_count) F(JageEachFn, each) \
    F(JageMainFn, main) F(void*, user)
#define JAGE_ABI_STRUCT_FRAME_RESULT(F) F(uint32_t, steps) F(uint32_t, behind) F(double, alpha) F(uint32_t, stopped) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_PACED_RESULT(F)                                                                                     \
    F(uint64_t, steps) F(int64_t, mean_late_ns) F(int64_t, p99_late_ns) F(int64_t, max_late_ns) F(uint64_t, slips) F(uint32_t, stopped) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_GC_STATS(F)                                                                                         \
    F(int64_t, pause_ns) F(int64_t, max_pause_ns) F(int64_t, allocated_bytes) F(int64_t, heap_bytes) F(int64_t, promoted_bytes) \
    F(uint32_t, gen0) F(uint32_t, gen1) F(uint32_t, gen2) F(uint32_t, reserved)

/* Engine services */
#define JAGE_ABI_STRUCT_RGBA(F) F(float, r) F(float, g) F(float, b) F(float, a)
/* text (const char*) and draw_list (void*) travel as 64-bit addresses: one layout, 112 bytes, on 32- and 64-bit ABIs */
#define JAGE_ABI_STRUCT_UI_EVENT(F)                                                                                         \
    F(uint32_t, kind) F(int32_t, button) F(float, x) F(float, y) F(float, panel_x) F(float, panel_y) F(float, wheel_x)       \
    F(float, wheel_y) F(uint32_t, modifiers) F(uint32_t, clicks) F(double, value) F(uint64_t, text) F(uint32_t, text_length) \
    F(uint32_t, stop) F(uint64_t, draw_list) F(float, rect_x) F(float, rect_y) F(float, rect_width) F(float, rect_height)       \
    F(float, pressure) F(float, radius) F(float, tilt_x) F(float, tilt_y) F(uint32_t, pointer_type) F(uint32_t, pointer_flags) \
    F(float, turn) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_UI_LAYOUT(F)                                                                                        \
    F(float, x) F(float, y) F(float, width) F(float, height) F(float, world_x) F(float, world_y) F(float, world_width)        \
    F(float, world_height) F(float, content_x) F(float, content_y) F(float, content_width) F(float, content_height)          \
    F(float, scroll_width) F(float, scroll_height) F(float, scroll_x) F(float, scroll_y)
#define JAGE_ABI_STRUCT_UI_STYLE(F)                                                                                         \
    F(uint32_t, display) F(uint32_t, visibility) F(uint32_t, position) F(uint32_t, overflow) F(float, opacity) F(float, font_size) \
    F(float, color_r) F(float, color_g) F(float, color_b) F(float, color_a) F(float, background_r) F(float, background_g)     \
    F(float, background_b) F(float, background_a) F(float, border_top) F(float, border_right) F(float, border_bottom)                \
    F(float, border_left) F(float, border_r) F(float, border_g) F(float, border_b) F(float, border_a) F(float, rotate)       \
    F(float, scale_x) F(float, scale_y) F(float, padding_top) F(float, padding_right) F(float, padding_bottom) F(float, padding_left) \
    F(float, margin_top) F(float, margin_right) F(float, margin_bottom) F(float, margin_left) F(float, border_right_r)           \
    F(float, border_right_g) F(float, border_right_b) F(float, border_right_a) F(float, border_bottom_r) F(float, border_bottom_g) \
    F(float, border_bottom_b) F(float, border_bottom_a) F(float, border_left_r) F(float, border_left_g) F(float, border_left_b)   \
    F(float, border_left_a)
#define JAGE_ABI_STRUCT_UI_PANEL(F)                                                                                       \
    F(uint64_t, target_texture) F(uint32_t, clear) F(uint32_t, scale_with_screen) F(float, clear_r) F(float, clear_g)        \
    F(float, clear_b) F(float, clear_a) F(float, reference_width) F(float, reference_height) F(float, match) F(float, scale)
#define JAGE_ABI_STRUCT_POINTER_STATE(F)                                                                                    \
    F(float, x) F(float, y) F(float, delta_x) F(float, delta_y) F(float, scroll_x) F(float, scroll_y) F(uint32_t, down)     \
    F(uint32_t, pressed) F(uint32_t, released) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_TOUCH_STATE(F) \
    F(uint64_t, id) F(int64_t, timestamp_ns) F(uint32_t, phase) F(uint32_t, flags) \
    F(float, x) F(float, y) F(float, normalized_x) F(float, normalized_y) F(float, delta_x) F(float, delta_y) \
    F(float, pressure) F(float, radius) F(float, tilt_x) F(float, tilt_y) F(uint32_t, pointer_type) F(float, turn)
#define JAGE_ABI_STRUCT_PEN_STATE(F) \
    F(uint32_t, flags) F(uint32_t, pressed) F(uint32_t, released) F(uint32_t, id) \
    F(float, x) F(float, y) F(float, delta_x) F(float, delta_y) \
    F(float, pressure) F(float, radius) F(float, tilt_x) F(float, tilt_y) F(float, turn) F(uint32_t, tablet)
/* sprite_info (manual 46, "Scripts"): the rect in texels from the texture's bottom-left corner, the border left, bottom, right, top;
   runtime 1 for a sprite sprite_create made, whose texture_width and texture_height are its texture's size now */
#define JAGE_ABI_STRUCT_SPRITE_INFO(F) \
    F(uint64_t, texture) F(uint32_t, x) F(uint32_t, y) F(uint32_t, width) F(uint32_t, height) \
    F(float, pivot_x) F(float, pivot_y) F(float, pixels_per_unit) F(uint32_t, border_left) F(uint32_t, border_bottom) \
    F(uint32_t, border_right) F(uint32_t, border_top) F(uint32_t, texture_width) F(uint32_t, texture_height) F(uint32_t, runtime) F(uint32_t, reserved)
/* app_suspend_state (manual 22, "Application"): size is sizeof as the caller knows it, the callee fills no more; cause 0 system sleep,
   1 background, 2 injected; previous_suspend_unix seconds since 1970, 0 without one; save_bound_ns the project's bound lowered by the platform's budget */
#define JAGE_ABI_STRUCT_SUSPEND_STATE(F) \
    F(uint32_t, size) F(uint8_t, suspended) F(uint8_t, cause) F(uint8_t, previous_run_suspended) F(uint8_t, reserved) \
    F(uint64_t, suspends) F(uint64_t, resumes) F(int64_t, last_slept_ns) F(int64_t, previous_suspend_unix) F(int64_t, save_bound_ns)
#define JAGE_ABI_STRUCT_GAMEPAD_STATE(F)                                                                                    \
    F(uint32_t, connected) F(uint32_t, down) F(uint32_t, pressed) F(uint32_t, released) F(float, left_x) F(float, left_y)  \
    F(float, right_x) F(float, right_y) F(float, left_trigger) F(float, right_trigger)
#define JAGE_ABI_STRUCT_GAMEPAD_INFO(F)                                                                                     \
    F(uint32_t, device_class) F(uint32_t, variant) F(uint32_t, source) F(uint32_t, vendor) F(uint32_t, product)             \
    F(char, name[48]) F(uint32_t, rumble)
/* input_joystick (manual 04, "Joysticks"): down, pressed and released hold the 16 buttons from bit 0, the trigger */
#define JAGE_ABI_STRUCT_JOYSTICK_STATE(F)                                                                                   \
    F(uint32_t, connected) F(uint32_t, down) F(uint32_t, pressed) F(uint32_t, released) F(float, stick_x) F(float, stick_y) \
    F(float, z) F(float, twist) F(float, hat_x) F(float, hat_y)
#define JAGE_ABI_STRUCT_INPUT_PRESS(F) F(uint32_t, kind) F(uint32_t, code) F(uint32_t, slot) F(uint32_t, order)
#define JAGE_ABI_STRUCT_MESH_INFO(F)                                                                                        \
    F(uint32_t, vertex_count) F(uint32_t, submesh_count) F(uint32_t, index_format) F(uint32_t, readable) F(float, min_x)     \
    F(float, min_y) F(float, min_z) F(float, max_x) F(float, max_y) F(float, max_z) F(uint32_t, uv_channels) F(uint32_t, attributes) \
    F(uint64_t, vertex_version) F(uint64_t, index_version) F(uint32_t, lod_count) F(uint32_t, reserved) F(float, lod_slope) F(float, lod_bias)
#define JAGE_ABI_STRUCT_DRAW_PARAMS(F)                                                                                      \
    F(uint64_t, mesh) F(uint64_t, material) F(uint64_t, property_block) F(uint32_t, submesh) F(uint32_t, layers)            \
    F(uint32_t, shadow_casting_mode) F(uint32_t, has_bounds) F(float, min_x) F(float, min_y) F(float, min_z) F(float, max_x) \
    F(float, max_y) F(float, max_z) F(uint32_t, sorting_layer) F(int32_t, order_in_layer)
#define JAGE_ABI_STRUCT_TEXTURE_INFO(F)                                                                                     \
    F(uint32_t, width) F(uint32_t, height) F(uint32_t, format) F(uint32_t, linear) F(uint32_t, filter) F(uint32_t, wrap_u)   \
    F(uint32_t, wrap_v) F(uint32_t, anisotropy) F(uint32_t, mip_chain) F(uint32_t, kind)

#define JAGE_ABI_STRUCT_PHYSICS_FILTER(F) F(uint64_t, ignore) F(uint64_t, ignore_also) F(uint32_t, layers) F(uint32_t, flags)
#define JAGE_ABI_STRUCT_PHYSICS_RAY(F)                                                                                       \
    F(JagePhysicsQueryFilter, filter) F(float, origin_x) F(float, origin_y) F(float, origin_z)                                \
    F(float, direction_x) F(float, direction_y) F(float, direction_z) F(float, max_distance) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_PHYSICS_SHAPE(F)                                                                                     \
    F(JagePhysicsQueryFilter, filter) F(uint32_t, shape) F(float, size_x) F(float, size_y) F(float, size_z)                    \
    F(float, rotation_x) F(float, rotation_y) F(float, rotation_z) F(float, rotation_w)                                       \
    F(float, origin_x) F(float, origin_y) F(float, origin_z) F(float, direction_x) F(float, direction_y) F(float, direction_z) \
    F(float, max_distance) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_PHYSICS_HIT(F)                                                                                       \
    F(uint64_t, collider) F(uint64_t, body) F(float, distance) F(float, point_x) F(float, point_y) F(float, point_z)           \
    F(float, normal_x) F(float, normal_y) F(float, normal_z) F(uint32_t, reserved) F(uint64_t, stable_id) F(uint32_t, chunk) F(uint32_t, reserved_end)
#define JAGE_ABI_STRUCT_PHYSICS_RESULT(F) F(JagePhysicsHit, hit) F(uint32_t, found) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_PHYSICS_MATERIAL(F) F(uint64_t, material) F(uint64_t, surface) F(float, friction) F(float, restitution) F(float, weight) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_PHYSICS_CONTACT(F)                                                                                   \
    F(uint64_t, step) F(uint64_t, a) F(uint64_t, b) F(uint64_t, stable_a) F(uint64_t, stable_b) F(uint64_t, material_a)       \
    F(uint64_t, material_b) F(uint32_t, chunk_a) F(uint32_t, chunk_b) F(uint32_t, kind) F(float, point_x) F(float, point_y)  \
    F(float, point_z) F(float, normal_x) F(float, normal_y) F(float, normal_z) F(float, speed) F(float, tangential_speed) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_TWEEN_RECORD(F)                                                                                     \
    F(uint64_t, entity) F(uint64_t, field_type) F(double, to0) F(double, to1) F(double, to2) F(double, to3)                  \
    F(double, duration) F(double, delay) F(double, rate) F(uint32_t, serial) F(uint32_t, tag) F(uint32_t, field_offset)     \
    F(int32_t, loops) F(uint16_t, ease) F(uint16_t, group) F(uint8_t, op) F(uint8_t, loop) F(uint8_t, flags)                \
    F(uint8_t, field_kind) F(uint8_t, field_components) F(uint8_t, pad0) F(uint8_t, pad1) F(uint8_t, pad2)
#define JAGE_ABI_STRUCT_TWEEN_QUEUE(F)                                                                                      \
    F(JageTweenRecord*, records) F(uint32_t, count) F(uint32_t, capacity) F(uint32_t, next_serial) F(uint32_t, generation)  \
    F(uint32_t, first_serial) F(uint32_t, watched) F(uint32_t, update_watched) F(uint32_t, active_delays)                   \
    F(uint16_t, world_slot) F(uint8_t, world_epoch) F(uint8_t, pad) F(uint32_t, reserved)
#define JAGE_ABI_STRUCT_TWEEN_HANDLE(F) F(uint64_t, owner) F(uint32_t, serial) F(uint8_t, lane) F(uint8_t, world_epoch) F(uint16_t, world_slot)
#define JAGE_ABI_STRUCT_TWEEN_EVENT(F) F(uint64_t, owner) F(uint32_t, serial) F(int32_t, loop) F(uint8_t, lane) F(uint8_t, slot) F(uint8_t, kind) F(uint8_t, pad)
#define JAGE_ABI_STRUCT_TWEEN_STAGE_RECORD(F)                                                                               \
    F(uint64_t, target) F(uint64_t, field_type) F(double, from0) F(double, from1) F(double, from2) F(double, from3)         \
    F(double, to0) F(double, to1) F(double, to2) F(double, to3) F(double, duration) F(double, delay) F(double, rate)        \
    F(uint32_t, serial) F(uint32_t, tag) F(uint32_t, field_offset) F(int32_t, loops) F(uint32_t, prop_offset)               \
    F(uint16_t, ease) F(uint16_t, group) F(uint16_t, prop_len) F(uint8_t, writer) F(uint8_t, point) F(uint8_t, loop)        \
    F(uint8_t, flags) F(uint8_t, field_kind) F(uint8_t, field_components) F(uint8_t, prop_kind) F(uint8_t, has_from)        \
    F(uint8_t, pad0) F(uint8_t, pad1)
#define JAGE_ABI_STRUCT_TWEEN_STAGE_QUEUE(F)                                                                                \
    F(JageTweenStageRecord*, records) F(uint8_t*, names) F(uint32_t, count) F(uint32_t, capacity)                           \
    F(uint32_t, name_bytes) F(uint32_t, name_capacity) F(uint32_t, next_serial) F(uint32_t, generation)                     \
    F(uint32_t, first_serial) F(uint32_t, watched) F(uint32_t, active_count) F(uint16_t, world_slot)                        \
    F(uint8_t, world_epoch) F(uint8_t, pad) F(uint64_t, frame_writes)
#define JAGE_ABI_STRUCT_TWEEN_MANAGED_VALUE(F)                                                                              \
    F(uint64_t, owner) F(uint32_t, serial) F(uint8_t, kind) F(uint8_t, components) F(uint16_t, pad)                         \
    F(double, v0) F(double, v1) F(double, v2) F(double, v3)
#define JAGE_ABI_STRUCT_TEXTURE_DRAW_OP(F)                                                                                  \
    F(uint32_t, kind) F(uint32_t, blend) F(uint32_t, mask_channel) F(uint32_t, has_clip)                                    \
    F(uint64_t, source_texture) F(uint64_t, mask_texture)                                                                   \
    F(float, r) F(float, g) F(float, b) F(float, a)                                                                         \
    F(float, x0) F(float, y0) F(float, x1) F(float, y1)                                                                     \
    F(float, p0) F(float, p1) F(float, p2) F(float, p3)                                                                     \
    F(float, hardness) F(float, rotation)                                                                                   \
    F(int32_t, clip_x) F(int32_t, clip_y) F(uint32_t, clip_w) F(uint32_t, clip_h)

typedef struct JagePhysicsQueryFilter JagePhysicsQueryFilter;
typedef struct JagePhysicsRayQuery JagePhysicsRayQuery;
typedef struct JagePhysicsShapeQuery JagePhysicsShapeQuery;
typedef struct JagePhysicsHit JagePhysicsHit;
typedef struct JagePhysicsQueryResult JagePhysicsQueryResult;
typedef struct JageJavaValue JageJavaValue;
typedef struct JageTweenRecord JageTweenRecord;
typedef struct JageTweenQueue JageTweenQueue;
typedef struct JageTweenHandle JageTweenHandle;
typedef struct JageTweenEvent JageTweenEvent;
typedef struct JageTweenStageRecord JageTweenStageRecord;
typedef struct JageTweenStageQueue JageTweenStageQueue;
typedef struct JageTweenManagedValue JageTweenManagedValue;
typedef struct JageInputPress JageInputPress;
typedef struct JageGamepadInfo JageGamepadInfo;
typedef struct JageTextureDrawOp JageTextureDrawOp;
typedef struct JagePenState JagePenState;
typedef struct JageSpriteInfo JageSpriteInfo;
typedef struct JagePhysicsMaterial JagePhysicsMaterial;
typedef struct JagePhysicsContact JagePhysicsContact;
typedef struct JageJoystickState JageJoystickState;

#define JAGE_ABI_GENERATED_STRUCTS(S)                                                                                       \
    S(JageTick, JAGE_ABI_STRUCT_TICK) S(JageFieldDesc, JAGE_ABI_STRUCT_FIELD_DESC)                                          \
    S(JageEnumEntry, JAGE_ABI_STRUCT_ENUM_ENTRY) S(JageTypeDesc, JAGE_ABI_STRUCT_TYPE_DESC) S(JageQueryDesc, JAGE_ABI_STRUCT_QUERY_DESC) \
    S(JageSystemDesc, JAGE_ABI_STRUCT_SYSTEM_DESC) S(JageFrameResult, JAGE_ABI_STRUCT_FRAME_RESULT)                          \
    S(JagePacedResult, JAGE_ABI_STRUCT_PACED_RESULT) S(JageGcStats, JAGE_ABI_STRUCT_GC_STATS) S(JageRgba, JAGE_ABI_STRUCT_RGBA) \
    S(JageUiEvent, JAGE_ABI_STRUCT_UI_EVENT) S(JageUiLayout, JAGE_ABI_STRUCT_UI_LAYOUT) S(JageUiStyle, JAGE_ABI_STRUCT_UI_STYLE) \
    S(JageUiPanel, JAGE_ABI_STRUCT_UI_PANEL) S(JagePointerState, JAGE_ABI_STRUCT_POINTER_STATE)                             \
    S(JageGamepadState, JAGE_ABI_STRUCT_GAMEPAD_STATE) S(JageMeshInfo, JAGE_ABI_STRUCT_MESH_INFO) S(JageTextureInfo, JAGE_ABI_STRUCT_TEXTURE_INFO) \
    S(JageDrawParams, JAGE_ABI_STRUCT_DRAW_PARAMS) S(JageQueryFilter, JAGE_ABI_STRUCT_QUERY_FILTER)                          \
    S(JagePhysicsQueryFilter, JAGE_ABI_STRUCT_PHYSICS_FILTER) S(JagePhysicsRayQuery, JAGE_ABI_STRUCT_PHYSICS_RAY)               \
    S(JagePhysicsShapeQuery, JAGE_ABI_STRUCT_PHYSICS_SHAPE) S(JagePhysicsHit, JAGE_ABI_STRUCT_PHYSICS_HIT)                      \
    S(JagePhysicsQueryResult, JAGE_ABI_STRUCT_PHYSICS_RESULT) S(JageTouchState, JAGE_ABI_STRUCT_TOUCH_STATE)                \
    S(JageJavaValue, JAGE_ABI_STRUCT_JAVA_VALUE)                                                                            \
    S(JageSuspendState, JAGE_ABI_STRUCT_SUSPEND_STATE)                                                                      \
    S(JageTweenRecord, JAGE_ABI_STRUCT_TWEEN_RECORD) S(JageTweenQueue, JAGE_ABI_STRUCT_TWEEN_QUEUE)                         \
    S(JageTweenHandle, JAGE_ABI_STRUCT_TWEEN_HANDLE) S(JageTweenEvent, JAGE_ABI_STRUCT_TWEEN_EVENT)                         \
    S(JageTweenStageRecord, JAGE_ABI_STRUCT_TWEEN_STAGE_RECORD) S(JageTweenStageQueue, JAGE_ABI_STRUCT_TWEEN_STAGE_QUEUE)   \
    S(JageTweenManagedValue, JAGE_ABI_STRUCT_TWEEN_MANAGED_VALUE)                                                           \
    S(JageInputPress, JAGE_ABI_STRUCT_INPUT_PRESS)                                                                          \
    S(JageGamepadInfo, JAGE_ABI_STRUCT_GAMEPAD_INFO)                                                                        \
    S(JageTextureDrawOp, JAGE_ABI_STRUCT_TEXTURE_DRAW_OP)                                                                   \
    S(JagePenState, JAGE_ABI_STRUCT_PEN_STATE)                                                                              \
    S(JageSpriteInfo, JAGE_ABI_STRUCT_SPRITE_INFO)                                                                          \
    S(JagePhysicsMaterial, JAGE_ABI_STRUCT_PHYSICS_MATERIAL) S(JagePhysicsContact, JAGE_ABI_STRUCT_PHYSICS_CONTACT)  \
    S(JageJoystickState, JAGE_ABI_STRUCT_JOYSTICK_STATE)

#define JAGE_ABI_STRUCTS(S) S(JageBuffer, JAGE_ABI_STRUCT_BUFFER) JAGE_ABI_GENERATED_STRUCTS(S)

typedef struct JageFieldDesc JageFieldDesc;
typedef struct JageEnumEntry JageEnumEntry;
typedef struct JageQueryDesc JageQueryDesc;
typedef struct JageTick JageTick;
typedef struct JageUiEvent JageUiEvent;

/* each runs on job workers, the others on the main thread */
typedef void (*JageEachFn)(JageWorld* world, JageChunk* chunk, const JageTick* tick, void* user);
typedef void (*JageMainFn)(JageWorld* world, const JageTick* tick, void* user);
typedef void (*JageRangeFn)(void* user, uint64_t begin, uint64_t end);
typedef int64_t (*JageControlFn)(uint32_t op, int64_t arg);
/* the managed runtime's UI dispatcher: user is the element's user value (ui_element_set_user); a handler sets stop to end the bubbling */
typedef void (*JageUiEventFn)(void* user, uint64_t element, JageUiEvent* event);
/* A null sample buffer releases the play token. */
typedef void (*JageAudioFillFn)(uint64_t token, float* samples, uint32_t count, uint64_t first, uint32_t rate);
/* a server check (manual 53) and an anti-cheat provider's callback */
typedef int32_t (*JageCheckFn)(void* user, void* context, const uint64_t* ids, const void* value, uint32_t size, double* result);
typedef int32_t (*JageProviderFn)(void* user, uint32_t operation, void* host, uint32_t connection, const uint8_t* data, uint32_t size);
/* An encrypted pack's key: writes 32 bytes to key and returns 1, or returns 0 when the game has none for the pack. */
typedef int32_t (*JagePackKeyFn)(void* user, const char* pack, uint32_t length, uint8_t* key);
/* A signal, terminal result, detach or released holds of one play with borrowed UTF-8 bytes. */
typedef void (*JageSequenceNotifyFn)(uint64_t cookie, uint64_t world_id, uint64_t serial, uint32_t event_kind,
                                     const char* name, uint32_t name_length, const char* payload, uint32_t payload_length);
/* One generated action call: the play (serial 0 on the simulation clock), its director, the clip's binding scope and index
   within the play, and the bound arguments as one borrowed JSON line. */
typedef void (*JageSequenceActionFn)(uint64_t cookie, JageWorld* world, uint64_t world_id, uint64_t serial, uint64_t director,
                                     uint32_t phase, uint32_t skipped, int64_t local_ns, uint32_t scope, uint32_t clip,
                                     const char* name, uint32_t name_length, const char* args, uint32_t args_length);
/* Managed tween event batch dispatcher called once per step when watched tweens emit events or a target dies. */
typedef void (*JageTweenDispatchFn)(JageWorld* world, const JageTweenEvent* events, uint32_t count);
/* Managed tween value batch dispatcher called once per frame point when managed-setter stage tweens advance. */
typedef void (*JageTweenManagedFn)(JageWorld* world, const JageTweenManagedValue* values, uint32_t count);
/* A script migration step: takes UTF-8 JSON object text (length bytes) and allocates migrated UTF-8 JSON via memory_alloc into out_text / out_length; 1 on success. */
typedef int32_t (*JageMigrationFn)(void* user, const char* json, uint32_t length, char** out_text, uint32_t* out_length);
/* An inspector button or condition method (manual 14, "Inspector attributes") on a value of its type: a button answers 0, a condition 1 or 0; -1 when it threw. */
typedef int32_t (*JageInspectorFn)(void* value);
/* A Java callback's handler (manual 22, "Java"): the method's UTF-16 name, its arguments (object handles live until it returns), result for an answer. */
typedef void (*JageJavaCallbackFn)(uint64_t callback, const uint16_t* method, uint32_t method_length, const JageJavaValue* args, uint32_t count, JageJavaValue* result, void* user);

#ifdef __cplusplus
#define JAGE_ABI_ALIGN8 alignas(8)
#elif defined(_MSC_VER)
#define JAGE_ABI_ALIGN8 __declspec(align(8))
#else
#define JAGE_ABI_ALIGN8 _Alignas(8)
#endif
/* 24 bytes, 8-byte aligned on both 32-bit and 64-bit targets so component columns match byte for byte. */
struct JageBuffer {
    JAGE_ABI_ALIGN8 void* data;
#if UINTPTR_MAX == 0xFFFFFFFFu
    uint32_t data_high;
#endif
    uint32_t count;
    uint32_t capacity;
    uint32_t element_size;
    uint32_t element_align;
};
#undef JAGE_ABI_ALIGN8
#define JAGE_ABI_STRUCT_MEMBER(type, name) type name;
#define JAGE_ABI_DECLARE_STRUCT(Name, LIST) struct Name { LIST(JAGE_ABI_STRUCT_MEMBER) };
JAGE_ABI_GENERATED_STRUCTS(JAGE_ABI_DECLARE_STRUCT)
#undef JAGE_ABI_DECLARE_STRUCT
typedef struct JageBuffer JageBuffer;
typedef struct JageTypeDesc JageTypeDesc;
typedef struct JageSystemDesc JageSystemDesc;
typedef struct JageFrameResult JageFrameResult;
typedef struct JagePacedResult JagePacedResult;
typedef struct JageGcStats JageGcStats;
typedef struct JageRgba JageRgba;
typedef struct JageUiLayout JageUiLayout;
typedef struct JageUiStyle JageUiStyle;
typedef struct JageUiPanel JageUiPanel;
typedef struct JagePointerState JagePointerState;
typedef struct JageGamepadState JageGamepadState;
typedef struct JageMeshInfo JageMeshInfo;
typedef struct JageTextureInfo JageTextureInfo;
typedef struct JageDrawParams JageDrawParams;
typedef struct JageQueryFilter JageQueryFilter;
typedef struct JageSuspendState JageSuspendState;

/* X(return type, name, (parameters), "doc"); append only, anything else raises JAGE_ABI_VERSION. */
#define JAGE_ABI_FUNCTIONS(X)                                                                                               \
    X(uint32_t, abi_version, (void), "JAGE_ABI_VERSION of the engine")                                                       \
    X(JageWorld*, world_create, (void), "a new empty world; world_destroy frees it")                                        \
    X(void, world_destroy, (JageWorld* world), "frees a world from world_create")                                            \
    X(uint64_t, world_entity_count, (JageWorld* world), "entities alive")                                                    \
    X(uint32_t, world_tick, (JageWorld* world), "the world tick change versions are stamped with")                           \
    X(uint64_t, world_hash, (JageWorld* world), "XXH64 over the whole state (chapter 06)")                                   \
    X(void, world_playback, (JageWorld* world), "plays every command buffer back; main thread, between steps")              \
    X(JageCommands*, world_commands, (JageWorld* world), "the calling thread's command buffer")                              \
    X(int32_t, world_snapshot_write, (JageWorld* world, const char* path), "writes a world snapshot file; 0 on failure")     \
    X(int32_t, world_snapshot_read, (JageWorld* world, const char* path), "replaces the world with a snapshot file; 0 on failure") \
    X(uint64_t, entity_create, (JageWorld* world, const uint64_t* types, uint32_t count), "a new entity with default components") \
    X(void, entity_destroy, (JageWorld* world, uint64_t entity), "destroys one entity; its children become roots")          \
    X(void, entity_destroy_subtree, (JageWorld* world, uint64_t entity), "destroys an entity and its descendants")            \
    X(int32_t, entity_alive, (JageWorld* world, uint64_t entity), "1 while the entity exists")                               \
    X(uint64_t, entity_instantiate, (JageWorld* world, uint64_t prefab), "a copy of an entity with every component value")  \
    X(void, entity_set_enabled, (JageWorld* world, uint64_t entity, int32_t enabled), "changes one entity. Saved Enabled applies to a subtree at scene or prefab creation. To hide a group, save its enabled members, disable them and restore only those members")       \
    X(int32_t, entity_enabled, (JageWorld* world, uint64_t entity), "1 when this entity is enabled, independent of its parent")                                        \
    X(uint32_t, entity_types, (JageWorld* world, uint64_t entity, uint64_t* out, uint32_t capacity), "the component types; returns the count") \
    X(void, component_add, (JageWorld* world, uint64_t entity, uint64_t type), "adds a component with its default value")    \
    X(void, component_remove, (JageWorld* world, uint64_t entity, uint64_t type), "removes a component")                      \
    X(int32_t, component_has, (JageWorld* world, uint64_t entity, uint64_t type), "1 when the entity has the component")      \
    X(void*, component_get, (JageWorld* world, uint64_t entity, uint64_t type), "write access, stamps the change version; null when absent") \
    X(const void*, component_read, (JageWorld* world, uint64_t entity, uint64_t type), "read access; null when absent")       \
    X(int32_t, component_set, (JageWorld* world, uint64_t entity, uint64_t type, const void* value, uint32_t size), "adds when missing and copies the value") \
    X(uint64_t, singleton, (JageWorld* world, uint64_t type), "the one entity with the component; 0 when none or several")   \
    X(uint32_t, buffer_data, (void* component, uint64_t type, uint32_t field, void** data), "a Buffer field's element count and data") \
    X(void*, buffer_resize, (void* component, uint64_t type, uint32_t field, uint32_t count), "resizes a Buffer field, returns its data") \
    X(void*, script_buffer_resize, (JageBuffer* buffer, uint32_t count), "resizes a script Buffer by its header, returns its data") \
    X(int32_t, hierarchy_set_parent, (JageWorld* world, uint64_t child, uint64_t parent), "sets (parent 0: clears) the parent; 0 when refused") \
    X(uint64_t, hierarchy_parent, (JageWorld* world, uint64_t entity), "the parent, 0 for a root")                           \
    X(uint32_t, hierarchy_children, (JageWorld* world, uint64_t entity, const uint64_t** children), "the children's ids")    \
    X(uint32_t, hierarchy_depth, (JageWorld* world, uint64_t entity), "0 for a root")                                          \
    X(JageQuery*, query_create, (JageWorld* world, const JageQueryDesc* desc), "a cached query; query_destroy frees it")     \
    X(void, query_destroy, (JageQuery* query), "frees a query")                                                               \
    X(uint32_t, query_chunk_count, (JageQuery* query), "refreshes the matched archetypes, returns the chunk count")           \
    X(JageChunk*, query_chunk, (JageQuery* query, uint32_t index), "a chunk of the last refresh")                            \
    X(uint64_t, query_entity_count, (JageQuery* query), "entities matched")                                                   \
    X(uint32_t, chunk_count, (JageChunk* chunk), "rows in the chunk")                                                        \
    X(const uint64_t*, chunk_entities, (JageChunk* chunk), "the entity ids of the rows")                                     \
    X(void*, chunk_column, (JageChunk* chunk, uint64_t type), "write access to a column, stamps its change version; null when absent") \
    X(const void*, chunk_column_read, (JageChunk* chunk, uint64_t type), "read access to a column; null when absent")        \
    X(int32_t, chunk_enabled, (JageChunk* chunk, uint32_t row), "1 when the row's entity is enabled")                        \
    X(uint32_t, chunk_change_version, (JageChunk* chunk, uint64_t type), "the world tick that last wrote the column")        \
    X(uint64_t, cmd_create, (JageCommands* commands, const uint64_t* types, uint32_t count), "a placeholder entity resolved at playback") \
    X(void, cmd_destroy, (JageCommands* commands, uint64_t entity), "records a destroy")                                     \
    X(void, cmd_add, (JageCommands* commands, uint64_t entity, uint64_t type), "records an add")                            \
    X(void, cmd_remove, (JageCommands* commands, uint64_t entity, uint64_t type), "records a remove")                       \
    X(void, cmd_set, (JageCommands* commands, uint64_t entity, uint64_t type, const void* value, uint32_t size), "records a value") \
    X(void, cmd_set_enabled, (JageCommands* commands, uint64_t entity, int32_t enabled), "records an enable change")         \
    X(int32_t, type_register, (const JageTypeDesc* types, uint32_t count), "registers a unit's script types at once, strings and defaults copied; 0 when refused") \
    X(uint32_t, type_size, (uint64_t type), "the registered size, 0 when unknown")                                            \
    X(uint32_t, type_align, (uint64_t type), "the registered alignment, 0 when unknown")                                     \
    X(uint64_t, type_layout, (uint64_t type), "hash of the size, alignment and every field's name, kind, offset, size and count") \
    X(uint64_t, intern, (const char* text, uint32_t length), "interns UTF-8 text as a StringId")                             \
    X(uint32_t, intern_text, (uint64_t id, const char** text), "the text of a StringId and its length")                     \
    X(JageSim*, sim_create, (JageWorld* world, uint32_t base_hz, int64_t epoch_ns), "a simulation of a world; sim_destroy frees it") \
    X(void, sim_destroy, (JageSim* sim), "frees a simulation from sim_create")                                                \
    X(JageWorld*, sim_world, (JageSim* sim), "the simulation's world")                                                        \
    X(uint32_t, sim_add_system, (JageSim* sim, const JageSystemDesc* desc), "schedules a system; 0xFFFFFFFF when refused")    \
    X(int32_t, sim_remove_system, (JageSim* sim, uint32_t system), "takes a system out of the schedule")                     \
    X(void, sim_frame, (JageSim* sim, int64_t real_ns, JageFrameResult* out), "advances by real time (chapter 17)")          \
    X(uint64_t, sim_run, (JageSim* sim, uint64_t steps), "runs base steps, returns the steps run")                            \
    X(uint64_t, sim_run_until, (JageSim* sim, uint64_t step), "runs until a step")                                             \
    X(uint64_t, sim_run_until_utc, (JageSim* sim, int64_t utc_ns), "runs until a simulated UTC")                              \
    X(void, sim_run_paced, (JageSim* sim, uint64_t steps, JagePacedResult* out), "runs steps paced to real time")             \
    X(uint64_t, sim_step_once, (JageSim* sim), "runs one base step")                                                           \
    X(void, sim_pause, (JageSim* sim, int32_t paused), "pauses frame()")                                                       \
    X(void, sim_set_pace, (JageSim* sim, uint32_t pace), "0 real time, 1 unbounded")                                          \
    X(int32_t, sim_set_scale, (JageSim* sim, uint32_t num, uint32_t den), "the time scale; 0 when out of range")             \
    X(void, sim_stop_at, (JageSim* sim, uint64_t step), "drivers stop and pause at a step (0 clears)")                       \
    X(void, sim_stop_at_utc, (JageSim* sim, int64_t utc_ns), "drivers stop and pause at a simulated UTC")                    \
    X(void, sim_state, (JageSim* sim, void* state), "writes the SimTimeState schema struct")                                  \
    X(int32_t, sim_restore, (JageSim* sim, const void* state), "restores a SimTimeState; 0 when refused")                     \
    X(uint64_t, sim_step, (JageSim* sim), "completed base steps")                                                              \
    X(int64_t, sim_now, (JageSim* sim), "simulated UTC in nanoseconds")                                                        \
    X(void, managed_alloc, (JageSim* sim, uint32_t system, int64_t bytes), "managed bytes one call of a system allocated")   \
    X(void, jobs_parallel_for, (const char* name, uint64_t count, uint64_t batch, JageRangeFn fn, void* user), "runs fn over [0, count) on the job pool and waits") \
    X(uint32_t, jobs_worker_count, (void), "job workers including the main thread")                                           \
    X(void*, memory_alloc, (uint64_t bytes, uint32_t align), "native memory outside every managed heap")                      \
    X(void, memory_free, (void* memory), "frees memory_alloc memory")                                                          \
    X(void, diag_emit, (int32_t severity, const char* subsystem, const char* text, uint32_t length), "a diagnostic (chapter 02)") \
    X(uint32_t, profile_name, (const char* text, uint32_t length), "a stable id of a zone or counter name")                   \
    X(void, profile_begin, (uint32_t name), "opens a profiler zone")                                                           \
    X(void, profile_end, (void), "closes the innermost zone")                                                                   \
    X(void, profile_counter, (uint32_t name, int64_t value), "a per-frame counter sample")                                    \
    X(int64_t, time_ns, (void), "the profiler clock in nanoseconds")                                                           \
    X(int64_t, realtime_ns, (void), "real time since the start in nanoseconds: of the process, in a fixed-rate run of its first frame by the host's frame clock") \
    X(void, entropy_fill, (uint8_t* out, uint32_t length), "random bytes: the system's secure generator, a fixed stream in a fixed-rate run") \
    X(void, managed_attach, (JageControlFn control), "the managed runtime's control hook; null detaches")                   \
    X(void, managed_report, (const JageGcStats* stats), "the managed runtime's GC report of one frame")                    \
    X(int32_t, system_declare, (JageSim* sim, const JageSystemDesc* desc, const char* doc), "records a scheduled system in the registry (system.list, docs) for the unit loading; it goes with the system or the unit; 0 when refused") \
    JAGE_ABI_SERVICES(X)                                                                                                    \
    JAGE_ABI_NET(X)                                                                                                         \
    X(uint64_t, cmd_instantiate, (JageCommands* commands, JageWorld* world, uint64_t prefab), "a placeholder copy of an entity resolved at playback: its components as they are now, a prefab marker left out") \
    JAGE_ABI_AUDIO(X)                                                                                                       \
    JAGE_ABI_ANIM(X)                                                                                                        \
    JAGE_ABI_PERSIST(X)                                                                                                     \
    JAGE_ABI_CSG(X)                                                                                                         \
    X(void, ui_element_measure_text, (uint64_t element, const char* text, uint32_t length, float max_width, float* out), "a text in the element's computed font, size and spacing, wrapped at max_width (0: unwrapped), ceiled to its panel's pixel grid: width and height into out[2] (UI Toolkit's MeasureTextSize)") \
    JAGE_ABI_PHYSICS(X)                                                                                                     \
    JAGE_ABI_SPLINE(X)                                                                                                      \
    JAGE_ABI_WATER(X)                                                                                                       \
    X(void, physics_release, (JageWorld* world), "drops the world's physics: bodies, events and history (a simulation's end and the world's destruction do it too)") \
    JAGE_ABI_AUDIO_PARAMETERS(X)                                                                                            \
    X(int32_t, weather_fog_layer, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the fog layer of the weather (manual 38, The fog layer) at a step into out[3]: extinction per metre at sea level, scale height in metres, scattering albedo; the weather zones over point blended in, point null: the world's; 0 when the world has no Weather (out holds the defaults)") \
    X(uint32_t, physics_move_pinch, (JageWorld* world, const float* in, uint32_t flags, uint64_t ignore, float* out, uint64_t* bodies), "physics_move with its pinch report (manual 35, Pinch): in[12] and flags as physics_move; out[10] position, ground normal, ground velocity, pinch depth; bodies[3] the body under it, then when pinched the floor holding it and the body it overlaps deepest; answers 1 when grounded plus 2 when it climbed a step plus 4 when it was pinched") \
    X(void, input_set_cursor, (uint32_t mode, int32_t visible), "how the host window holds the cursor (JAGE_CURSOR_*) and whether it shows; in force while the window has the focus") \
    X(uint32_t, input_cursor, (int32_t* visible), "the cursor mode the game asked for (JAGE_CURSOR_*) and whether it shows") \
    JAGE_ABI_DRAWS(X)                                                                                                       \
    JAGE_ABI_VOXEL(X)                                                                                                       \
    JAGE_ABI_AR(X)                                                                                                          \
    X(int32_t, input_native_key, (uint32_t code, uint32_t query), "a key by the platform's own code (Android's KeyEvent code), also one no key value names: DOWN, or PRESSED or RELEASED in this input frame") \
    X(uint64_t, native_library_open, (const char* name, uint32_t length, char* error, uint32_t capacity), "a native library of the game by name (jage_x: libjage_x.so, .dylib or jage_x.dll; on Android from the APK's lib/arm64-v8a, player.native_libraries) or by path, loaded once and kept until the process ends: its handle, 0 when it does not load with the reason into error up to capacity bytes") \
    X(void*, native_library_symbol, (uint64_t library, const char* name, uint32_t length), "an exported symbol of a library native_library_open loaded, null when it has none") \
    JAGE_ABI_PLAYER(X)                                                                                                      \
    JAGE_ABI_CAPTURE(X)                                                                                                    \
    JAGE_ABI_CONTENT_HASH(X)                                                                                               \
    JAGE_ABI_ECS_FILTERS(X)                                                                                                \
    JAGE_ABI_TEXT_SNAPSHOTS(X)                                                                                             \
    JAGE_ABI_PHYSICS_QUERIES(X)                                                                                            \
    JAGE_ABI_UI_INTERACTION(X)                                                                                             \
    JAGE_ABI_INPUT_HISTORY(X)                                                                                              \
    JAGE_ABI_TOUCH(X)                                                                                                      \
    JAGE_ABI_AR_APPENDED(X)                                                                                                \
    JAGE_ABI_RUNTIME_APPENDED(X)                                                                                           \
    JAGE_ABI_PRECISION_APPENDED(X)                                                                                          \
    JAGE_ABI_UPDATES(X)                                                                                                     \
    JAGE_ABI_PLAYER_APPENDED(X)                                                                                             \
    JAGE_ABI_PHYSICS_BODY_QUERIES(X)                                                                                        \
    JAGE_ABI_QUALITY(X)                                                                                                     \
    JAGE_ABI_NET_APPENDED(X)                                                                                                \
    JAGE_ABI_AR_ROUTE(X)                                                                                                    \
    JAGE_ABI_RENDER_APPENDED(X)                                                                                             \
    JAGE_ABI_FAULT_APPENDED(X)                                                                                              \
    JAGE_ABI_JAVA(X)                                                                                                        \
    JAGE_ABI_UI_CANCEL(X)                                                                                                   \
    JAGE_ABI_UI_SAFE_AREA(X)                                                                                                \
    JAGE_ABI_UI_LIST_VIEW(X)                                                                                                \
    JAGE_ABI_LIFECYCLE(X)                                                                                                   \
    JAGE_ABI_SPEECH(X)                                                                                                      \
    JAGE_ABI_UI_APPENDED(X)                                                                                                 \
    JAGE_ABI_APP_PATHS(X)                                                                                                   \
    JAGE_ABI_NATIVE_LIBRARY(X)                                                                                              \
    JAGE_ABI_LOCALIZATION_APPENDED(X)                                                                                       \
    JAGE_ABI_LOG_APPENDED(X)                                                                                                \
    JAGE_ABI_UI_FONTS(X)                                                                                                    \
    JAGE_ABI_NET_TOKENS(X)                                                                                                 \
    JAGE_ABI_RENDER_OVERRIDES(X)                                                                                           \
    JAGE_ABI_FRAME_COMPOSED(X)                                                                                             \
    JAGE_ABI_UI_FIELD_WRAPPER(X)                                                                                           \
    JAGE_ABI_NET_VERSION(X)                                                                                                \
    JAGE_ABI_GAME_IDENTITY(X)                                                                                              \
    JAGE_ABI_NET_CORRECTIONS(X)                                                                                            \
    JAGE_ABI_PLAYER_PRESENT(X)                                                                                             \
    JAGE_ABI_RENDER_NAMES(X)                                                                                               \
    JAGE_ABI_SCREEN_CAPTURE_BYTES(X)                                                                                         \
    JAGE_ABI_VISUAL_READY(X)                                                                                               \
    JAGE_ABI_ASSETS_BIND(X)                                                                                                \
    JAGE_ABI_TWEEN(X)                                                                                                      \
    JAGE_ABI_TWEEN_STAGE(X)                                                                                                \
    JAGE_ABI_AUDIO_APPENDED(X)                                                                                             \
    JAGE_ABI_MIGRATION(X)                                                                                                  \
    JAGE_ABI_INPUT_REBIND(X)                                                                                                \
    JAGE_ABI_INPUT_DEVICES(X)                                                                                               \
    JAGE_ABI_INPUT_GLYPHS(X)                                                                                               \
    JAGE_ABI_NET_EARLIER(X)                                                                                                \
    JAGE_ABI_PARTICLE_STOP(X)                                                                                              \
    JAGE_ABI_AUDIO_FILE(X)                                                                                                 \
    JAGE_ABI_TEXTURE_DRAW(X)                                                                                               \
    JAGE_ABI_PEN(X)                                                                                                        \
    JAGE_ABI_UI_VECTOR(X)                                                                                                  \
    JAGE_ABI_KV_COMMIT(X)                                                                                                  \
    JAGE_ABI_SHARE(X)                                                                                                      \
    JAGE_ABI_SHARE_ALBUM(X)                                                                                                \
    JAGE_ABI_HAPTICS(X)                                                                                                    \
    JAGE_ABI_JAVA_CALLBACKS(X)                                                                                             \
    JAGE_ABI_MATERIAL_DRAW(X)                                                                                              \
    JAGE_ABI_PACKAGES(X)                                                                                                   \
    JAGE_ABI_AR_EXPOSURE(X)                                                                                                \
    JAGE_ABI_UI_DOCUMENT_NAME(X)                                                                                           \
    JAGE_ABI_ANNOTATE(X)                                                                                                   \
    JAGE_ABI_SPRITES(X)                                                                                                    \
    JAGE_ABI_UI_SCENE_DOCUMENTS(X) \
    JAGE_ABI_SKIN(X) \
    JAGE_ABI_TEXTURE_UPLOADS(X) \
    JAGE_ABI_NAVIGATION(X) \
    JAGE_ABI_VEGETATION(X) \
    JAGE_ABI_NET_SIMULATED(X) \
    JAGE_ABI_QUALITY_TIER(X) \
    JAGE_ABI_NAVIGATION_APPENDED(X) \
    JAGE_ABI_INSPECTOR(X) \
    JAGE_ABI_PARTICLE_GRAPH(X) \
    JAGE_ABI_SURFACE_AUDIO(X) \
    JAGE_ABI_TEXTURE_READBACK_ASYNC(X) \
    JAGE_ABI_NAV_GRAPH(X) \
    JAGE_ABI_SERVER_OPTIONS(X) \
    JAGE_ABI_UI_NAVIGATION(X) \
    JAGE_ABI_MENUS(X) \
    JAGE_ABI_SETTINGS(X) \
    JAGE_ABI_REPORTS(X) \
    JAGE_ABI_PRIVACY(X) \
    JAGE_ABI_ACHIEVEMENTS(X) \
    JAGE_ABI_PLATFORM_SERVICES(X) \
    JAGE_ABI_PHYSICAL_ANIMATION(X) \
    JAGE_ABI_UI_COMPONENT_BINDINGS(X) \
    JAGE_ABI_RELAY(X) \
    JAGE_ABI_VOICE(X) \
    JAGE_ABI_CHARACTER(X) \
    JAGE_ABI_WORLD_LIVE(X) \
    JAGE_ABI_AUTHORITY(X) \
    JAGE_ABI_SEQUENCE(X) \
    JAGE_ABI_CAMERA(X) \
    X(uint32_t, net_version_status, (JageWorld* world), "latest join or switch version status: 0 none, 1 update required, 2 server outdated, 3 incompatible") \
    JAGE_ABI_AUDIO_ENVIRONMENT(X) \
    JAGE_ABI_PHYSICS_MATERIAL(X) \
    JAGE_ABI_SURFACE_SOUNDS(X) \
    JAGE_ABI_AUDIO_ROOMS(X) \
    JAGE_ABI_AUDIO_EFFECTS(X) \
    JAGE_ABI_PHYSICS_GRAVITY(X) \
    JAGE_ABI_PHYSICS_JOINTS(X) \
    JAGE_ABI_HOSTING(X) \
    JAGE_ABI_MODULE(X) \
    X(const uint64_t*, jage_buffer_version, (JageBuffer* buffer), "version slot of a borrowed script buffer, invalidated on resize and destruction") \
    X(double, jage_math_sin, (double x), "deterministic sin from core") \
    X(double, jage_math_cos, (double x), "deterministic cos from core") \
    X(double, jage_math_tan, (double x), "deterministic tan from core") \
    X(double, jage_math_asin, (double x), "deterministic asin from core") \
    X(double, jage_math_acos, (double x), "deterministic acos from core") \
    X(double, jage_math_atan, (double x), "deterministic atan from core") \
    X(double, jage_math_atan2, (double y, double x), "deterministic atan2 from core") \
    X(double, jage_math_pow, (double x, double y), "deterministic pow from core") \
    X(double, jage_math_exp, (double x), "deterministic exp from core") \
    X(double, jage_math_log, (double x), "deterministic log from core") \
    X(double, jage_math_log2, (double x), "deterministic log2 from core") \
    JAGE_ABI_AUDIO_STREAM(X) \
    JAGE_ABI_AUDIO_HEAD(X) \
    JAGE_ABI_AUDIO_MUSIC(X) \
    JAGE_ABI_AUDIO_LINES(X) \
    JAGE_ABI_UI_FONT_RELEASE(X) \
    JAGE_ABI_WATER_FLOW(X) \
    JAGE_ABI_TERRAIN_LAYER(X) \
    JAGE_ABI_TRAVERSAL(X) \
    JAGE_ABI_NET_DRAW(X) \
    JAGE_ABI_VOICE_REPLAY(X) \
    JAGE_ABI_NET_WEB(X) \
    JAGE_ABI_QUERY_LOOP(X) \
    JAGE_ABI_START_GATE(X) \
    JAGE_ABI_NET_EXCHANGE(X) \
    JAGE_ABI_TEXT_FORMAT(X) \
    JAGE_ABI_WATER_DROPS(X) \
    JAGE_ABI_STREAMED_WORLD(X) \
    JAGE_ABI_ASSET_NAME(X) \
    JAGE_ABI_UI_CUSTOM_STYLE(X) \
    JAGE_ABI_LOCALIZED_ASSETS(X) \
    JAGE_ABI_LOC_TABLE_LOAD(X) \
    JAGE_ABI_PHYSICS_MOTOR_TURN(X) \
    JAGE_ABI_CLOUD_TYPE(X) \
    JAGE_ABI_CLIP_CONTACTS(X) \
    JAGE_ABI_MOVE_MODIFIERS(X) \
    JAGE_ABI_MOVE_SIGNALS(X) \
    JAGE_ABI_ANIM_LAYER_ENABLED(X) \
    JAGE_ABI_WEATHER_GUSTS(X) \
    JAGE_ABI_WEATHER_POINT_GUST(X) \
    JAGE_ABI_INPUT_CONTROLS(X) \
    JAGE_ABI_WATER_FALLS(X) \
    JAGE_ABI_TERRAIN_RELIEF(X) \
    JAGE_ABI_MOVE_REACTIONS(X) \
    JAGE_ABI_CLOUD_HEIGHTS(X) \
    JAGE_ABI_PROGRAMS(X) \
    JAGE_ABI_NET_BORDER(X) \
    JAGE_ABI_LARGE_WORLD(X) \
    JAGE_ABI_NET_SIMULATED_TOKEN(X) \
    JAGE_ABI_SCENE_ASSETS(X) \
    JAGE_ABI_PROBE_REQUESTS(X) \
    JAGE_ABI_UI_TEXT_DRAWN(X) \
    JAGE_ABI_VEGETATION_LEVELS(X) \
    JAGE_ABI_LOD_CHOICE(X) \
    X(uint32_t, load_ready, (JageWorld* world, uint32_t kind, uint64_t id, double x, double z, uint32_t whole), "presentation only: asset bind, scene, chunk or position (kind 0 to 3) has its coarse view or whole content, including ended failures") \
    X(uint64_t, render_texture_create_format, (const char* name, uint32_t length, uint32_t width, uint32_t height, uint32_t format), "a render texture in the requested channel layout") \
    X(uint32_t, texture_info_gpu_format, (uint64_t texture, char* out, uint32_t capacity), "actual device format name after filtering and drawing requirements, empty without a resident texture") \
    X(uint64_t, texture_encode_file_snapshot, (uint64_t texture, void** data), "2D .texture file with native texel precision and sampler, free with memory_free") \
    JAGE_ABI_AUDIO_RESIDENT(X) \
    JAGE_ABI_WATER_WRITE(X) \
    JAGE_ABI_LAN(X) \
    JAGE_ABI_WORLD_TEXT(X) \
    JAGE_ABI_LIGHTING(X) \
    JAGE_ABI_WORLD_LABELS(X) \
    JAGE_ABI_PEN_TABLET(X) \
    JAGE_ABI_DAYLIGHT(X) \
    JAGE_ABI_WORLD_PANELS(X)

#define JAGE_ABI_WORLD_PANELS(X) \
    X(uint64_t, ui_panel_raycast, (JageWorld* world, const float* ray, float reach, float* hit), "pick a panel, return distance, layout x and y, point and obstruction") \
    X(int32_t, ui_panel_pointer, (JageWorld* world, const float* ray, uint32_t kind, uint32_t pointer, float wheel), "drive a panel pointer with id 16 through 31") \
    X(void, ui_panel_focus, (JageWorld* world, uint64_t entity), "give keyboard input to a world panel")

#define JAGE_ABI_WORLD_LABELS(X) \
    X(uint64_t, ui_label_document, (JageWorld* world), "the screen document of this world's labels") \
    X(uint64_t, ui_label_element, (JageWorld* world, uint64_t entity), "the element made for this WorldLabel") \
    X(void, ui_label_text, (JageWorld* world, uint64_t entity, const char* text, uint32_t length), "replace the displayed label text or restore with an empty value") \
    X(uint64_t, ui_label_attach, (JageWorld* world, uint64_t element, uint64_t entity, const double* position, const void* component, uint32_t size), "anchor a label document child to an entity or a point") \
    X(void, ui_label_move, (JageWorld* world, uint64_t handle, const double* position), "move a point label") \
    X(void, ui_label_detach, (JageWorld* world, uint64_t handle), "stop placing a label document child") \
    X(int32_t, ui_label_state, (JageWorld* world, uint64_t entity, uint64_t handle, float* values, uint32_t* flags), "read the last placement into five floats and the slot and flags") \
    X(uint32_t, ui_label_keep, (JageWorld* world, uint64_t element), "reserve a screen element's rectangle") \
    X(void, ui_label_release, (JageWorld* world, uint32_t id), "release a reserved rectangle") \
    X(void, ui_label_settle, (JageWorld* world), "settle all labels at the next picture")

#define JAGE_ABI_WORLD_TEXT(X) \
    X(void, ui_world_text_set, (JageWorld* world, uint64_t entity, const char* text, uint32_t length), "sets the displayed text without changing the saved WorldText component") \
    X(void, ui_world_text_measure, (const void* component, uint32_t size, const char* text, uint32_t length, float* wh), "width and height of a WorldText in metres before the Transform")

/* Light that changed at once (manual 15, "The light changes at once"), appended at the end of JageApi. */
#define JAGE_ABI_LIGHTING(X) \
    X(void, render_refresh_lighting, (const double* box), "presentation only: the light changed at once, in a world box (six doubles, its least corner, then its greatest) or everywhere when null: the cells of the bounced light there are lit first and their new light replaces the old")

/* The tablets a pen's samples come from (manual 22), appended at the end of JageApi. */
#define JAGE_ABI_PEN_TABLET(X) \
    X(uint32_t, input_tablet_snapshot, (uint32_t tablet, char** text), "one owned text: the key of JagePenState.tablet, a line end and its name; the key is pen for one the system does not name; exact byte length, free text with memory_free")

/* Play in the local network (manual 29), appended at the end of JageApi. */
#define JAGE_ABI_LAN(X) \
    X(uint64_t, net_lan_search, (uint32_t discovery_port, uint32_t milliseconds), "looks for games of the local network on a background job for 1 to 60000 ms; port 0 is 47800; a handle, 0 when refused") \
    X(uint32_t, net_lan_search_state, (uint64_t search), "bit 0 while it searches, the rest counts the changes of its games; 0 without such a search") \
    X(uint64_t, net_lan_search_games, (uint64_t search, void** data), "the games so far, each as four u16 (players, most players, bytes of the name, bytes of the address with its discovery port) and both texts; free data with memory_free, returns its bytes") \
    X(void, net_lan_search_end, (uint64_t search), "stops a search and forgets it") \
    X(uint32_t, net_lan_join_code, (JageWorld* world), "the join code a hosted server world of the local network takes now, 0 for another world") \
    X(int32_t, net_lan_join, (JageWorld* world, const char* address, uint32_t length, uint32_t join_code), "a client world asks the host at a numeric address with its discovery port on a background job and connects once it is let in; 0 when refused at once") \
    X(uint32_t, net_lan_join_state, (JageWorld* world), "how that join stands: 0 none, 1 asking, 2 connecting, 3 joined, 4 wrong code, 5 no answer, 6 other version, 7 full, 8 the host takes no code now, 9 not admitted, 10 closed")

#define JAGE_ABI_WATER_WRITE(X) \
    X(int32_t, water_write_flow_file, (const char* path, uint32_t length, const float* rect, uint32_t width, uint32_t height, const float* cells, uint32_t count, const uint8_t* white, uint32_t white_count), "atomically write a JAGEFLOW file from rect[4], width by height triples of vx, vz and turbulence, and zero or one white water byte per cell, 0 on failure")

#define JAGE_ABI_AUDIO_RESIDENT(X) \
    X(uint64_t, audio_clip_load_memory, (uint64_t asset), "request a resident copy of a project audio asset on the clip worker, returning a clip handle or 0")

#define JAGE_ABI_LOD_CHOICE(X) \
    X(uint64_t, renderer_lod_choice, (JageWorld* world, uint64_t entity), "last camera's wanted and drawn LOD in low and high halves, each one plus the level or zero for none")

#define JAGE_ABI_VEGETATION_LEVELS(X) \
    X(uint32_t, vegetation_plant_levels, (uint32_t plant, double* out, uint32_t capacity), "the levels of a plant row of the drawn vegetation as the last frame drew them, four values a level into out, up to capacity: triangles, the metres it starts at, one of N places (N), the places drawn; returns the levels, 0 when nothing draws cells or the table has no such row")

#define JAGE_ABI_UI_TEXT_DRAWN(X) \
    X(int32_t, ui_document_all_text_drawn, (uint64_t document), "1 when the current paint of the document drew every visible text in full")

#define JAGE_ABI_PROBE_REQUESTS(X) \
    X(uint32_t, reflection_probe_render, (JageWorld* world, uint64_t entity), "request a Realtime probe capture, zero on refusal") \
    X(uint32_t, reflection_probe_status, (JageWorld* world, uint32_t request), "poll a probe capture without waiting: 0 refused or unknown, 1 pending, 2 finished")

#define JAGE_ABI_SCENE_ASSETS(X) \
    X(uint32_t, scene_load_assets_snapshot, (JageWorld* world, uint32_t scene, void** data), "sorted distinct asset ids of the expanded scene once prepared, also while held, as uint64_t values, free with memory_free")

#define JAGE_ABI_WATER_FLOW(X) \
    X(int32_t, water_set_flow_field, (JageWorld* world, uint64_t entity, const float* rect, uint32_t width, uint32_t height, const float* cells, uint32_t count), "set or replace a Water current in world metres, rect[4] min x,z and max x,z, count cells of vx,vz in m/s and turbulence, x first from min z, copied during the call, 0 on failure") \
    X(int32_t, water_clear_flow_field, (JageWorld* world, uint64_t entity), "remove the runtime current on a Water entity, 0 without Water")

/* Numbers and dates per language (manual 12, "Number and date formats"), appended at the end of JageApi; every profile. Each returns the
   text's byte length, above capacity the size needed and out untouched. An empty language is the one text_format_language names. */
#define JAGE_ABI_TEXT_FORMAT(X) \
    X(uint32_t, text_format_integer, (const char* language, uint32_t language_length, int64_t value, const char* format, uint32_t format_length, char* out, uint32_t capacity), "an integer in the language's form; 0xFFFFFFFF for a format the engine does not carry (reported once)") \
    X(uint32_t, text_format_unsigned, (const char* language, uint32_t language_length, uint64_t value, const char* format, uint32_t format_length, char* out, uint32_t capacity), "as text_format_integer for an unsigned integer") \
    X(uint32_t, text_format_double, (const char* language, uint32_t language_length, double value, const char* format, uint32_t format_length, char* out, uint32_t capacity), "as text_format_integer for a double: custom patterns on 15 digits") \
    X(uint32_t, text_format_single, (const char* language, uint32_t language_length, float value, const char* format, uint32_t format_length, char* out, uint32_t capacity), "as text_format_integer for a float: custom patterns on 7 digits") \
    X(uint32_t, text_format_date, (const char* language, uint32_t language_length, int32_t year, uint32_t month, uint32_t day, uint32_t hour, uint32_t minute, uint32_t second, const char* format, uint32_t format_length, char* out, uint32_t capacity), "a Gregorian date and time in the language's form; 0xFFFFFFFF bad format (reported once), 0xFFFFFFFE no such date") \
    X(uint32_t, text_format_language, (char* out, uint32_t capacity), "the language an empty language formats in: the localisation's in effect, empty (the invariant row) in a build without localisation")
#define JAGE_ABI_WATER_FALLS(X) \
    X(uint32_t, water_falls, (JageWorld* world, uint64_t river, float* out, uint64_t* pools, uint32_t capacity), "a river's waterfalls from its start on, 21 floats each: edge xyz, landing xyz, the level way over the edge xz, width, width at the landing, height in m, seconds, m/s over the edge and at the landing, m2/s over each metre of it, strands, foam, spray, mist, wet, pool (0 none, 1 river, 2 lake, 3 sea); pools: the water each lands in or 0; out and pools hold capacity falls, either may be null; returns how many there are")

#define JAGE_ABI_WORLD_LIVE(X) \
    X(const uint64_t*, world_live_slot, (JageWorld* world, uint64_t* id_out), "the engine's atomic live-id slot for a live world (holds the world's never-reused id while alive, 0 once destroyed), writing its id to id_out; null and 0 for null or a destroyed world without dereferencing it")

#define JAGE_ABI_CHARACTER(X) \
    X(int32_t, character_skeleton, (const char* path, uint32_t length, const float* scale, uint32_t count, float* joints, float* inverse, float* height, float* ground), "68 scales to 127 XYZ positions, 127 column-major inverse bind matrices, height and ground in metres, zero on failure") \
    X(uint32_t, character_vertices, (const char* path, uint32_t length, const float* scale, uint32_t count, const float* identity, uint32_t weights, uint32_t level, float* vertices, uint32_t capacity), "rest vertices in metres for 68 scales and 45 identities (weights 45) or 45 identities followed by 64 contours (weights 109), capacity and return in vertices, zero on failure")

#define JAGE_ABI_AUTHORITY(X) \
    X(uint64_t, authority_declare, (JageWorld* world, const char* name, uint32_t length, uint32_t kind), "declare a named server check") \
    X(int32_t, authority_event_check, (JageWorld* world, uint64_t type, uint64_t check, JageCheckFn fn, void* user), "check an event before delivery, null removes the check") \
    X(int32_t, authority_query, (void* context, uint32_t op, uint64_t a, uint64_t b, double* out), "during a check: position, distance or visibility") \
    X(int32_t, authority_report, (JageWorld* world, uint64_t connection, uint64_t check, double measured, double limit, uint64_t detail), "record a violation, returns response plus one") \
    X(int32_t, authority_report_player, (JageWorld* world, uint64_t reporter, uint64_t target, uint64_t category, const char* text, uint32_t length), "record a player report without points") \
    X(int32_t, authority_allow, (JageWorld* world, uint64_t entity, uint32_t kind, uint32_t ticks), "allow a teleport or movement") \
    X(int32_t, authority_ledger, (JageWorld* world, const char* name, uint32_t length, int64_t amount, uint32_t burn), "book a server mint or burn") \
    X(uint32_t, authority_score, (JageWorld* world, uint64_t connection), "current score in 1/256 points") \
    X(int32_t, authority_set_policy, (JageWorld* world, const char* json, uint32_t length), "replace the server policy atomically") \
    X(uint32_t, authority_policy_snapshot, (JageWorld* world, char* out, uint32_t capacity), "policy JSON bytes") \
    X(uint32_t, authority_violations_snapshot, (JageWorld* world, char* out, uint32_t capacity), "violations of this tick as JSON") \
    X(int32_t, anticheat_register, (const char* name, uint32_t length, const char* version, uint32_t version_length, uint32_t roles, JageProviderFn fn, void* user), "attach a provider, null removes it") \
    X(int32_t, anticheat_send, (void* host, uint32_t connection, const uint8_t* bytes, uint32_t length), "queue opaque reliable provider bytes, zero on refusal") \
    X(void, anticheat_local_state, (void* host, uint32_t state, uint32_t reason, const char* text, uint32_t length), "client integrity") \
    X(void, anticheat_peer_state, (void* host, uint32_t connection, uint32_t state), "server verification result") \
    X(void, anticheat_peer_action, (void* host, uint32_t connection, uint32_t action, uint32_t reason, const char* text, uint32_t length), "request a policy response") \
    X(uint32_t, anticheat_info_snapshot, (JageWorld* world, char* out, uint32_t capacity), "provider states as JSON")

/* Query batches (manual 35, "Script queries"): flags 1 statics, 2 kinematics, 4 dynamics, 8 triggers, 16 XY; zero layers or flags: the C++
   default filter. On the calling thread in input order, between steps: during a sync or step they query nothing and report an error. */
#define JAGE_ABI_PHYSICS_QUERIES(X)                                                                                         \
    X(uint32_t, physics_raycast_batch, (JageWorld* world, const JagePhysicsRayQuery* queries, uint32_t count, JagePhysicsQueryResult* out, uint32_t capacity), "the nearest hit of each ray (physics::raycast) into out; min(count, capacity) queries, a miss zeroed with chunk 0xFFFFFFFF; the queries done") \
    X(uint32_t, physics_raycast_any_batch, (JageWorld* world, const JagePhysicsRayQuery* queries, uint32_t count, uint8_t* out, uint32_t capacity), "whether each ray hits anything, 1 or 0 into out; min(count, capacity) queries; the queries done") \
    X(uint32_t, physics_raycast_all_batch, (JageWorld* world, const JagePhysicsRayQuery* queries, uint32_t count, JagePhysicsHit* hits, uint32_t hit_capacity, uint32_t hits_per_query, uint32_t* totals, uint32_t total_capacity), "every hit of each ray (physics::raycast_all): query i writes up to hits_per_query hits from hits[i * hits_per_query] and its full count into totals[i]; hits_per_query 0 counts only; the queries done, those whose slot and total fit") \
    X(uint32_t, physics_sweep_batch, (JageWorld* world, const JagePhysicsShapeQuery* queries, uint32_t count, JagePhysicsQueryResult* out, uint32_t capacity), "the first hit of each sphere (0), box (1) or capsule (2) moved along its direction (physics::sweep), sizes as Collider; as physics_raycast_batch") \
    X(uint32_t, physics_overlap_batch, (JageWorld* world, const JagePhysicsShapeQuery* queries, uint32_t count, JagePhysicsHit* hits, uint32_t hit_capacity, uint32_t hits_per_query, uint32_t* totals, uint32_t total_capacity), "the colliders each shape overlaps at its origin (physics::overlap), direction and distance unused; slots and totals as physics_raycast_all_batch")

#define JAGE_ABI_UI_CANCEL(X) \
    X(int32_t, ui_element_cancel, (uint64_t element), "dispatches a navigation cancel from the element, a disabled one too: an open number pad takes it first, else trickle-down and bubble; 1 when the pad or a handler (stop or prevent) took it")

#define JAGE_ABI_UI_SAFE_AREA(X) \
    X(void, ui_document_set_safe_insets, (uint64_t document, const float* insets), "insets[4] top, right, bottom, left in layout units, the game's own; negative and non-finite values count as 0; null returns to the platform's insets (zero where the platform reports none)") \
    X(void, ui_document_safe_area, (uint64_t document, float* insets, float* rect), "insets[4] top, right, bottom, left and rect[4] x, y, width, height of the safe rectangle in layout units; either may be null; zeros for an unknown document")

#define JAGE_ABI_UI_VECTOR(X) \
    X(uint32_t, ui_paint_vector, (void* draw_list, const float* commands, uint32_t count, uint32_t flags, const JageRgba* color, float width, uint32_t join, uint32_t cap, float miter_limit), "fills or strokes a path in a PAINT event: count floats of JAGE_VECTOR_OP_* commands in the painted element's coordinates (origin its border box's top-left), clipped to that box, antialiased; 1 drawn, 0 refused (an unknown op, a cut or non-finite operand, a negative radius, a path past the tessellator's vertex, band, span or work limit or with coordinates out of range: nothing drawn)")

/* An atomic multi-key commit on a key-value store (manual 33, "Batches"), appended at the end of JageApi. */
#define JAGE_ABI_KV_COMMIT(X) \
    X(int32_t, kv_commit, (uint64_t store, const uint32_t* ops, uint32_t count, const char* bytes, uint64_t length), "applies count operations as one durable commit, all or none: ops holds count triples (JAGE_KV_SET or JAGE_KV_DELETE, key length, value length), bytes each operation's key then its value in order and length their sum; 1 committed (also for count 0), 0 refused with nothing written")

/* The photo gallery and the share sheet (manual chapter 04, "Gallery and share sheet"): the consumer's calls on the frame thread, events
   taken at frame end. Results JAGE_SHARE_OK ...; outcomes JAGE_SHARE_SAVED ... */
#define JAGE_ABI_SHARE(X) \
    X(void, share_select, (uint32_t backend), "0 system, 1 null; a request open on the old backend ends with Failed") \
    X(uint32_t, share_state, (void), "JAGE_SHARE_GALLERY and JAGE_SHARE_SHEET when the selected backend offers them, JAGE_SHARE_ALBUM when a save may name an album, JAGE_SHARE_OPEN while a request is open") \
    X(uint32_t, share_text_snapshot, (uint32_t which, char** text), "JAGE_SHARE_TEXT_BACKEND, _REASON (why the gallery or the sheet is missing), _ALBUM_REASON or _ALBUM_SKIPPED; exact bytes, free text with memory_free") \
    X(int32_t, share_save, (const char* path, uint32_t path_length, const char* name, uint32_t name_length, uint64_t* id), "saves a PNG or JPEG image or an MP4 or MOV video into the photo gallery under name (empty: the file's), asking for the permission first; the request's id into id; JAGE_SHARE_OK or why it was refused") \
    X(int32_t, share_open, (const char* subject, uint32_t subject_length, const char* text, uint32_t text_length, const char* files, uint32_t files_length, uint64_t* id), "opens the system share sheet with subject, text and the files (paths separated by line feeds, at most 8); the request's id into id; JAGE_SHARE_OK or why it was refused") \
    X(uint32_t, share_event, (uint64_t* id, uint32_t* outcome, char* detail, uint32_t capacity), "the oldest outcome: id, JAGE_SHARE_SAVED ... JAGE_SHARE_FAILED, the detail into detail when it fits, and then it is taken; 1 plus the detail's length, 0 when none") \
    X(int32_t, share_null, (uint32_t op, uint32_t arg, const char* text, uint32_t length), "the null backend's script: JAGE_SHARE_NULL_CONFIGURE or _COMPLETE; 1 when it acted")

#define JAGE_ABI_SHARE_ALBUM(X) \
    X(int32_t, share_save_album, (const char* path, uint32_t path_length, const char* name, uint32_t name_length, const char* album, uint32_t album_length, uint64_t* id), "share_save into the album of that name, made on first use (non-empty, at most 100 bytes, one folder name); JAGE_SHARE_NOT_SUPPORTED without JAGE_SHARE_ALBUM")

/* The device's own haptics, a phone's vibrator (manual chapter 04, "Device haptics"): calls on the frame thread that never wait for the
   device. Results JAGE_HAPTICS_OK ...; kinds JAGE_HAPTICS_IMPACT ... */
#define JAGE_ABI_HAPTICS(X) \
    X(void, haptics_select, (uint32_t backend), "0 system, 1 null") \
    X(uint32_t, haptics_state, (void), "JAGE_HAPTICS_AVAILABLE when the selected backend drives haptics, JAGE_HAPTICS_SETTING_OFF while the system's touch-feedback setting is off") \
    X(uint32_t, haptics_text_snapshot, (uint32_t which, char** text), "JAGE_HAPTICS_TEXT_BACKEND or _REASON (why there are none or why they are off); exact bytes, free text with memory_free") \
    X(int32_t, haptics_play, (uint32_t kind, uint32_t style, float seconds), "plays JAGE_HAPTICS_IMPACT (style light 0, medium 1, heavy 2), _SELECTION, _NOTIFICATION (style success 0, warning 1, error 2) or _VIBRATE for seconds (more than 0, at most 5); JAGE_HAPTICS_OK or why nothing played") \
    X(void, haptics_null, (uint32_t flags, const char* reason, uint32_t length), "configures the null backend: JAGE_HAPTICS_NULL_AVAILABLE and _OFF, the reason it states; forgets what it played") \
    X(uint32_t, haptics_null_played, (uint32_t index, uint32_t* kind, uint32_t* style, uint32_t* milliseconds), "how many effects the null backend recorded (the last 256); the one at index, oldest first, into the pointers when it exists")

/* Java calling back into the game (manual 04, "Java callbacks"; manual 22, "Java"), appended at the end of JageApi. */
#define JAGE_ABI_JAVA_CALLBACKS(X) \
    X(int32_t, java_callback, (JageJavaCallbackFn fn, void* user, uint32_t delivery, uint64_t* out), "status; a callback id: JAGE_JAVA_FRAME runs fn on the main thread in the next poll_events, JAGE_JAVA_IMMEDIATE on Java's thread before the Java call returns (an answer in result)") \
    X(void, java_callback_drop, (uint64_t callback), "no call of it starts afterwards; waits for a running call unless called from inside it") \
    X(int32_t, java_implement, (uint64_t callback, const JageJavaValue* interfaces, uint32_t count, uint64_t* out), "status; a Java object implementing the named interfaces (String values) whose every method call reaches the callback")

/* Material draws into textures (manual 15, "Drawing with materials"), appended at the end of JageApi. */
#define JAGE_ABI_MATERIAL_DRAW(X) \
    X(int32_t, texture_blit_material, (uint64_t source, uint64_t dest, uint64_t material, int32_t pass), "Graphics.Blit with a material: its colour pass on a full-screen triangle into a render or runtime texture, the source (0 none) bound as the material's _BlitTexture, _MainTex or _BaseMap; pass 0 or -1; 1 drawn, 0 refused, -1 no renderer bound") \
    X(int32_t, texture_draw_mesh, (uint64_t dest, uint64_t mesh, uint32_t submesh, uint64_t material, const float* matrix, const float* view_projection, const float* clear_color), "one mesh with a material into a render or runtime texture: column-major world matrix and view-projection (JAGE's clip depth 0 to 1), null the identity; clear_color null keeps the texture, else four floats it is cleared to first; 1 drawn, 0 refused, -1 no renderer bound")

#define JAGE_ABI_UI_LIST_VIEW(X) \
    X(uint64_t, ui_element_list_view, (uint64_t element), "the ScrollView that scrolls a virtual list whose box holds its whole extent; 0 when the list scrolls itself or the element is no virtual list")

#define JAGE_ABI_INPUT_HISTORY(X)                                                                                           \
    X(void, net_input_clear, (JageWorld* world, uint64_t entity, uint64_t type), "clears this entity's stored input history for one component type; an absent history stays absent; sampling and receipt can add new entries")

/* A ray against one body, the closest points of a shape or a body's own shape, a collider's triangles (manual 35, "Queries"):
   filters and refusals as the batches above; out of the caller's buffers, so a call allocates no managed memory. */
#define JAGE_ABI_PHYSICS_BODY_QUERIES(X)                                                                                    \
    X(uint32_t, physics_raycast_body_batch, (JageWorld* world, const uint64_t* bodies, const JagePhysicsRayQuery* queries, uint32_t count, JagePhysicsQueryResult* out, uint32_t capacity), "the nearest hit of each ray on bodies[i] alone (physics::raycast_body) into out; min(count, capacity) queries, a miss zeroed with chunk 0xFFFFFFFF; the queries done") \
    X(uint32_t, physics_closest_points_batch, (JageWorld* world, const JagePhysicsShapeQuery* queries, uint32_t count, JagePhysicsHit* hits, uint32_t hit_capacity, uint32_t hits_per_query, uint32_t* totals, uint32_t total_capacity), "the closest point of each collider within max_distance of each sphere (0), box (1) or capsule (2) at its origin (physics::closest_points): distance (negative: overlap depth), the collider's point and normal toward the shape; query i from hits[i * hits_per_query], its full count in totals[i]; the queries done") \
    X(uint32_t, physics_closest_points_body, (JageWorld* world, uint64_t body, float max_distance, const JagePhysicsQueryFilter* filter, JagePhysicsHit* hits, uint32_t capacity), "the closest points of the colliders within max_distance of the body's own shape at its pose, the body left out (physics::closest_points_of); the full count, at most capacity written") \
    X(uint32_t, physics_shape_triangles, (JageWorld* world, uint64_t entity, float* out, uint32_t capacity), "the whole shape of the body that holds the entity's collider as world-space triangles (physics::shape_triangles): three vertices of three floats each into out; the full vertex count, at most capacity vertices written")

/* Engine services (manual chapter 22, "Engine services"; a build without one answers 0): text in as UTF-8 with a length, out into
   the caller's buffer returning the full length; documents, elements, meshes, textures and materials are 64-bit handles. */
#define JAGE_ABI_SERVICES(X)                                                                                                \
    X(uint32_t, service_available, (uint32_t service), "1 when the build carries the service (JAGE_SERVICE_*)")                \
    X(void, services_frame, (float dt), "a host frame of the services: scene loads, every document's update and render target") \
    X(void, sim_set_capture_framerate, (JageSim* sim, uint32_t hz), "every frame() counts 1 / hz seconds (Time.captureFramerate); 0 turns it off") \
    X(uint32_t, sim_capture_framerate, (JageSim* sim), "the capture frame rate, 0 when off")                                \
    X(uint64_t, sim_frames, (JageSim* sim), "frames driven through frame()")                                                  \
    X(double, sim_elapsed, (JageSim* sim), "seconds of simulated time at the end of the last completed step")                \
    X(double, sim_time_scale, (JageSim* sim), "the time scale, 0 while paused")                                               \
    X(int32_t, sim_set_time_scale, (JageSim* sim, double scale), "0 pauses, another value becomes the exact scale; 0 when refused") \
    X(double, sim_frame_seconds, (JageSim* sim), "the real seconds the last frame() counted")                               \
    X(void, sim_present, (JageSim* sim, int64_t real_ns), "a frame whose steps an explicit driver ran: counts it and runs Presentation") \
    X(void, ui_attach, (JageUiEventFn dispatch), "the managed runtime's UI dispatcher; null detaches")                       \
    X(uint64_t, ui_document_create, (float width, float height), "a document with the default stylesheet; ui_document_destroy frees it") \
    X(void, ui_document_destroy, (uint64_t document), "frees a document and its tree")                                      \
    X(uint64_t, ui_document_root, (uint64_t document), "the root element")                                                    \
    X(uint64_t, ui_document_of, (uint64_t element), "the document an attached element belongs to, 0 when detached")          \
    X(int32_t, ui_document_load, (uint64_t document, const char* markup, uint32_t length), "replaces the tree with markup; 0 when the markup does not parse, which keeps the tree") \
    X(int32_t, ui_document_add_style, (uint64_t document, const char* uss, uint32_t length, const char* name, uint32_t name_length), "adds a stylesheet, without what it has issues for; 0 for a released document") \
    X(uint32_t, ui_document_issues, (uint64_t document, char* out, uint32_t capacity), "the markup and stylesheet issues, one per line") \
    X(void, ui_document_set_size, (uint64_t document, float width, float height), "the layout size in UI pixels")           \
    X(void, ui_document_set_panel, (uint64_t document, const JageUiPanel* panel), "the target texture, the clear and the scaling of the panel") \
    X(void, ui_document_panel, (uint64_t document, JageUiPanel* out), "the panel settings and the scale in use")            \
    X(int32_t, ui_document_update, (uint64_t document, float dt), "the cascade, transitions, bindings and layout; 1 when anything changed") \
    X(void, ui_document_pointer, (uint64_t document, const JageUiEvent* event), "a pointer event (POINTER_DOWN, POINTER_UP, POINTER_MOVE, WHEEL) at panel_x, panel_y") \
    X(void, ui_document_key, (uint64_t document, uint32_t key, uint32_t modifiers), "a key press for the focused element")    \
    X(void, ui_document_text, (uint64_t document, const char* utf8, uint32_t length), "typed text for the focused text field") \
    X(uint64_t, ui_document_pick, (uint64_t document, float x, float y), "the topmost pickable element at a panel point")       \
    X(uint64_t, ui_document_focused, (uint64_t document), "the focused element")                                             \
    X(int32_t, ui_document_set_data, (uint64_t document, const char* json, uint32_t length), "the bound data (bind, bind-selected and bind-loc paths); 0 when it does not parse") \
    X(int32_t, ui_document_set_value, (uint64_t document, const char* path, uint32_t path_length, const char* json, uint32_t length), "one value of the bound data at a dotted path") \
    X(uint32_t, ui_document_data, (uint64_t document, char* out, uint32_t capacity), "the bound data as JSON, with what the controls wrote back") \
    X(int32_t, ui_document_set_language, (uint64_t document, const char* source, uint32_t source_length, const char* language, uint32_t length), "loc and bind-loc texts from a terms source in a language; 0 when refused") \
    X(int32_t, ui_document_render, (uint64_t document, uint8_t* rgba, uint32_t width, uint32_t height), "renders the document to RGBA8 rows top-down; 0 without a device") \
    X(uint64_t, ui_element_create, (const char* type, uint32_t length), "a detached element of a control type (jage ui types)") \
    X(void, ui_element_release, (uint64_t element), "the caller lets go of the handle: a detached element is freed with its subtree") \
    X(int32_t, ui_element_alive, (uint64_t element), "1 while the element exists; any other ui_element_* call on a released handle reports a script-ui error once per call name")                                           \
    X(void, ui_element_set_user, (uint64_t element, void* user), "the value the dispatcher receives for the element")       \
    X(void*, ui_element_user, (uint64_t element), "the user value")                                                         \
    X(uint32_t, ui_element_type, (uint64_t element, char* out, uint32_t capacity), "the control type")                     \
    X(uint64_t, ui_element_parent, (uint64_t element), "the parent, 0 for a root or a detached element")                     \
    X(uint32_t, ui_element_child_count, (uint64_t element), "the number of children")                                        \
    X(uint64_t, ui_element_child, (uint64_t element, uint32_t index), "a child, 0 past the end")                            \
    X(uint32_t, ui_element_index, (uint64_t element), "the index in the parent")                                            \
    X(int32_t, ui_element_insert, (uint64_t parent, uint32_t index, uint64_t child), "moves an element under parent at index (0xFFFFFFFF: last); 0 when it would contain itself") \
    X(void, ui_element_remove, (uint64_t element), "detaches the element from its parent; it stays alive")                   \
    X(void, ui_element_clear, (uint64_t element), "detaches every child")                                                    \
    X(uint32_t, ui_element_text, (uint64_t element, char* out, uint32_t capacity), "the text of a Label, Button or TextField") \
    X(void, ui_element_set_text, (uint64_t element, const char* text, uint32_t length), "sets the text")                    \
    X(uint32_t, ui_element_name, (uint64_t element, char* out, uint32_t capacity), "the name")                              \
    X(void, ui_element_set_name, (uint64_t element, const char* name, uint32_t length), "sets the name")                     \
    X(int32_t, ui_element_has_class, (uint64_t element, const char* name, uint32_t length), "1 when the class is on the element") \
    X(void, ui_element_set_class, (uint64_t element, const char* name, uint32_t length, int32_t on), "adds or removes a class") \
    X(uint32_t, ui_element_classes, (uint64_t element, char* out, uint32_t capacity), "the classes, space separated")       \
    X(void, ui_element_set_style, (uint64_t element, const char* property, uint32_t property_length, const char* value, uint32_t value_length), "an inline declaration; an empty value removes it") \
    X(uint32_t, ui_element_inline_style, (uint64_t element, const char* property, uint32_t property_length, char* out, uint32_t capacity), "an inline value; 0xFFFFFFFF when the element has none; JAGE_UI_RELEASED_ELEMENT when the element was released") \
    X(void, ui_element_style, (uint64_t element, JageUiStyle* out), "the computed style")                                   \
    X(int32_t, ui_element_state, (uint64_t element, uint32_t state), "a state (JAGE_UI_STATE_*)")                             \
    X(void, ui_element_set_state, (uint64_t element, uint32_t state, int32_t on), "sets enabled, focusable, picking or checked") \
    X(uint32_t, ui_element_attribute, (uint64_t element, const char* key, uint32_t key_length, char* out, uint32_t capacity), "an attribute; 0xFFFFFFFF when unset; JAGE_UI_RELEASED_ELEMENT when the element was released") \
    X(void, ui_element_set_attribute, (uint64_t element, const char* key, uint32_t key_length, const char* value, uint32_t length), "sets an attribute (low, high, max-length, password, choices, bind)") \
    X(double, ui_element_value, (uint64_t element), "the value of a slider, toggle or progress bar, the chosen line of a dropdown or list") \
    X(void, ui_element_set_value, (uint64_t element, double value, int32_t notify), "sets the value, clamped to low and high, or a dropdown's chosen line; notify sends CHANGE") \
    X(void, ui_element_layout, (uint64_t element, JageUiLayout* out), "the laid-out boxes; a virtual list's scroll_y is its rows' offset in the viewport that shows them")                                  \
    X(void, ui_element_set_scroll, (uint64_t element, float x, float y), "a scroll view's offset, clamped to the content; a virtual list's rows' offset (y; x ignored), which moves the view of a list that follows one")    \
    X(void, ui_element_scroll_to, (uint64_t scroll_view, uint64_t element), "scrolls so the element is in view")             \
    X(uint32_t, ui_element_query, (uint64_t element, const char* selector, uint32_t length, uint64_t* out, uint32_t capacity), "the subtree's matches of a selector in document order; returns the count") \
    X(void, ui_element_listen, (uint64_t element, uint32_t mask), "the event kinds the dispatcher receives for the element")    \
    X(void, ui_element_focus, (uint64_t element), "focuses the element")                                                    \
    X(void, ui_element_repaint, (uint64_t element), "paints the element again in the next update")                         \
    X(void, ui_element_bring_to_front, (uint64_t element), "the last child of its parent, drawn above its siblings")         \
    X(void, ui_element_send, (uint64_t element, uint32_t kind), "sends an event to the element as input would (SUBMIT, CLICK)") \
    X(void, ui_element_set_image, (uint64_t element, uint64_t texture), "an Image's texture (a runtime or render texture, 0 for none)") \
    X(void, ui_paint_path, (void* draw_list, const float* points, uint32_t count, float width, const JageRgba* color, uint32_t flags), "draws x, y pairs in a PAINT event: a line strip (CLOSED closes it) or a filled polygon (FILL)") \
    X(void, ui_paint_mesh, (void* draw_list, const float* vertices, uint32_t vertex_count, const uint32_t* indices, uint32_t index_count, uint64_t texture), "draws triangles in a PAINT event: x, y, u, v, r, g, b, a per vertex (texture coordinates top-down), indices in threes; the texture (0: none) is multiplied by the colour") \
    X(uint32_t, ui_element_background, (uint64_t element, char* out, uint32_t capacity), "the computed background image: jage-texture:<id>, asset:<path> or empty; the length") \
    X(void, ui_element_navigate, (uint64_t element, uint32_t direction), "sends a navigation move (JAGE_NAV_*) to the element as an arrow key would: trickle-down, bubble, then the focus moves unless prevented") \
    X(void, input_poll, (void), "pumps the platform's events into a new input frame (a host that polls itself does not call it)") \
    X(int32_t, input_key, (uint32_t key, uint32_t query), "a key (0: any key): DOWN, or PRESSED or RELEASED in this input frame")          \
    X(int32_t, input_mouse_button, (uint32_t button, uint32_t query), "a mouse button (0 left, 1 right, 2 middle)")        \
    X(void, input_pointer, (JagePointerState* out), "the pointer: position in pixels from the top-left, motion and scroll of this input frame") \
    X(void, input_gamepad, (uint32_t index, JageGamepadState* out), "a gamepad slot's buttons and axes")                    \
    X(uint32_t, input_text, (char* out, uint32_t capacity), "the text typed in this input frame")                            \
    X(uint32_t, input_key_named, (const char* name, uint32_t length), "the key a name or a character of the current layout stands for, 0 for none") \
    X(uint32_t, input_key_label, (uint32_t key, char* out, uint32_t capacity), "the label the current keyboard layout prints on a key; the length") \
    X(uint32_t, input_keyboard_layout, (char* out, uint32_t capacity), "the current keyboard layout's id; the length")         \
    X(void, input_inject_keys, (const uint32_t* keys, uint32_t count), "the injected keyboard: these keys held, the others up") \
    X(void, input_inject_text, (const char* utf8, uint32_t length), "injected typing")                                      \
    X(void, input_inject_pointer, (const JagePointerState* state), "the injected mouse: x, y, scroll and the buttons held (down)") \
    X(uint32_t, input_add_gamepad, (void), "a virtual gamepad's slot, 0xFFFFFFFF when every slot is taken")                   \
    X(void, input_remove_gamepad, (uint32_t index), "removes a virtual gamepad")                                            \
    X(int32_t, input_inject_gamepad, (uint32_t index, const JageGamepadState* state), "a virtual gamepad's buttons (down) and axes") \
    X(void, input_reset_injected, (void), "releases every injected key, button and finger and the virtual gamepads")         \
    X(void, input_set_rumble, (uint32_t index, float low, float high), "gamepad motors from 0 to 1")                          \
    X(int64_t, app_get, (uint32_t setting), "an application value (JAGE_APP_*)")                                              \
    X(int32_t, app_set, (uint32_t setting, int64_t value), "sets an application value (JAGE_APP_*), including the loading screen and cover timeouts; 0 when refused") \
    X(uint32_t, app_text, (uint32_t which, char* out, uint32_t capacity), "an application path or name (JAGE_APP_*)")       \
    X(uint32_t, app_arguments, (char* out, uint32_t capacity), "the process's command line, each argument ended by a NUL; the length") \
    X(void, app_quit, (int32_t code), "asks the host to end with an exit code")                                              \
    X(int32_t, app_open_url, (const char* url, uint32_t length), "opens a URL in the default application")                   \
    X(uint32_t, app_resolutions, (uint32_t* out, uint32_t capacity), "the display modes of the host window's display as width, height and refresh rate in millihertz, smallest first; the count") \
    X(int32_t, app_set_resolution, (uint32_t width, uint32_t height, uint32_t mode), "the host window's size in pixels and its mode (JAGE_APP_WINDOW_MODE values); 0 without a window") \
    X(uint32_t, loc_languages, (char* out, uint32_t capacity), "the project's enabled languages, one JSON line each with code, name and native name; the length") \
    X(uint32_t, loc_language, (char* out, uint32_t capacity), "the current language code; the length")                    \
    X(int32_t, loc_set_language, (const char* code, uint32_t length, int32_t persist), "switches the language by code or name, persist keeps the choice; 0 when unknown") \
    X(uint32_t, loc_sources, (char* out, uint32_t capacity), "the names of the project's localisation sources, one per line; the length") \
    X(void, loc_initialize, (const char* saved, uint32_t length), "picks the language again: the saved choice given, else the preference, the device language, the first enabled one") \
    X(uint32_t, loc_localize, (const char* key, uint32_t length, char* out, uint32_t capacity), "a term's text in the current language, its length; 0xFFFFFFFF when no source defines it") \
    X(uint32_t, prefs_get, (const char* key, uint32_t key_length, char* out, uint32_t capacity), "a preference; 0xFFFFFFFF when unset") \
    X(void, prefs_set, (const char* key, uint32_t key_length, const char* value, uint32_t length), "sets a preference")      \
    X(void, prefs_delete, (const char* key, uint32_t key_length), "removes a preference (an empty key removes every one)")    \
    X(int32_t, prefs_save, (void), "writes the preferences file; 0 when the write failed")                                   \
    X(uint32_t, scene_load, (JageWorld* world, const char* name, uint32_t length, int32_t single, int32_t async), "loads a scene document into the world's scene flow; 0 with the reason in scene_issues(0)") \
    X(uint32_t, scene_state, (JageWorld* world, uint32_t scene), "LOADING, LOADED or FAILED; instantiates finished loads first") \
    X(uint32_t, scene_active, (JageWorld* world), "the active scene, 0 for none")                                            \
    X(int32_t, scene_set_active, (JageWorld* world, uint32_t scene), "makes a loaded scene active")                        \
    X(int32_t, scene_unload, (JageWorld* world, uint32_t scene), "destroys the scene's entities")                          \
    X(uint32_t, scene_name, (JageWorld* world, uint32_t scene, char* out, uint32_t capacity), "the scene's document name") \
    X(uint32_t, scene_issues, (JageWorld* world, uint32_t scene, char* out, uint32_t capacity), "the issues of the load, one per line") \
    X(uint32_t, scene_list, (JageWorld* world, uint32_t* out, uint32_t capacity), "the loaded scenes, the persistent scope first") \
    X(int32_t, scene_adopt, (JageWorld* world, uint64_t entity, uint32_t scene), "gives an entity to a scene; scene 1 is the persistent scope") \
    X(uint64_t, prefab_handle, (const char* name, uint32_t length), "a prefab document's handle (\"prefabs/<name>\"): an entity every world resolves to its template of the prefab, loaded on first use; 0 for an empty name") \
    X(uint32_t, prefab_name, (uint64_t handle, char* out, uint32_t capacity), "the prefab a handle names (\"prefabs/<name>\"); 0 for an entity that is no prefab handle") \
    X(uint32_t, entity_name, (JageWorld* world, uint64_t entity, char* out, uint32_t capacity), "an entity's name: its EntityName, else the name its scene document gave it") \
    X(uint64_t, asset_find, (const char* key, uint32_t length, uint32_t by), "an asset id by its id text, legacy id, resource key or path; 0 for none") \
    X(uint64_t, asset_size, (uint64_t asset), "the bytes of the asset's source, 0 when it does not read")                    \
    X(uint64_t, asset_read, (uint64_t asset, void* out, uint64_t capacity), "copies the source bytes; returns the size")    \
    X(uint32_t, asset_path, (uint64_t asset, char* out, uint32_t capacity), "the path below assets/")                       \
    X(uint64_t, mesh_create, (const char* name, uint32_t length), "a runtime mesh: one empty submesh, 16-bit indices")       \
    X(void, mesh_destroy, (uint64_t mesh), "releases a runtime mesh")                                                        \
    X(int32_t, mesh_set, (uint64_t mesh, uint32_t attribute, const void* data, uint32_t count, uint32_t submesh, int32_t keep_bounds), "an attribute (JAGE_MESH_*); 0 when it does not fit") \
    X(uint32_t, mesh_get, (uint64_t mesh, uint32_t attribute, void* out, uint32_t capacity, uint32_t submesh), "an attribute's elements; returns the count") \
    X(int32_t, mesh_info, (uint64_t mesh, JageMeshInfo* out), "counts, index format and bounds; 0 for an unknown mesh")     \
    X(int32_t, mesh_configure, (uint64_t mesh, uint32_t index_format, uint32_t submeshes, const float* bounds), "the index format, the submesh count (0 keeps it) and the bounds (min, max; null keeps them)") \
    X(int32_t, mesh_recalculate, (uint64_t mesh, uint32_t what), "bounds, normals or tangents (JAGE_MESH_BOUNDS ...)")      \
    X(void, mesh_clear, (uint64_t mesh), "no vertices, one empty submesh")                                                   \
    X(void, mesh_set_lod_count, (uint64_t mesh, uint32_t count), "the Mesh LOD count (1 drops the levels); the ranges follow per submesh") \
    X(int32_t, mesh_set_lods, (uint64_t mesh, uint32_t submesh, const uint32_t* ranges, uint32_t count), "a submesh's LOD ranges as start, count pairs of its indices") \
    X(uint32_t, mesh_lods, (uint64_t mesh, uint32_t submesh, uint32_t* out, uint32_t capacity), "a submesh's LOD ranges as start, count pairs; returns the pairs") \
    X(void, mesh_set_lod_curve, (uint64_t mesh, float slope, float bias), "the LOD selection curve") \
    X(uint64_t, texture_create, (const char* name, uint32_t length, uint32_t width, uint32_t height, uint32_t format, int32_t linear, int32_t mip_chain), "a runtime texture, transparent black") \
    X(uint64_t, render_texture_create, (const char* name, uint32_t length, uint32_t width, uint32_t height), "a render texture a camera or a panel draws into") \
    X(void, texture_destroy, (uint64_t texture), "releases a runtime or render texture")                                    \
    X(int32_t, texture_info, (uint64_t texture, JageTextureInfo* out), "size, format and sampler; 0 for an unknown texture")  \
    X(int32_t, texture_set_sampler, (uint64_t texture, uint32_t filter, uint32_t wrap_u, uint32_t wrap_v, uint32_t anisotropy), "filter 0 point, 1 bilinear, 2 trilinear; wrap 0 repeat, 1 clamp, 2 mirror, 3 mirror_once; anisotropy 0 to 16") \
    X(int32_t, texture_pixels, (uint64_t texture, int32_t write, uint32_t x, uint32_t y, uint32_t width, uint32_t height, void* data, uint32_t format), "reads or writes a block of texels (JAGE_PIXELS_*), rows top-down") \
    X(int32_t, texture_resize, (uint64_t texture, uint32_t width, uint32_t height, uint32_t format), "a new size and format, transparent black") \
    X(int32_t, texture_apply, (uint64_t texture), "uploads the texels written since the last apply at the next frame")                   \
    X(int32_t, texture_load_image, (uint64_t texture, const void* encoded, uint64_t size), "decodes PNG, JPEG, TGA, HDR or EXR into the texture") \
    X(uint64_t, texture_encode_png, (uint64_t texture, void* out, uint64_t capacity), "PNG bytes; returns the size")       \
    X(int32_t, texture_read_render, (uint64_t render_texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint64_t texture, uint32_t dst_x, uint32_t dst_y), "copies a block of a render texture into a runtime texture (ReadPixels)") \
    X(int32_t, camera_render, (JageWorld* world, uint64_t camera), "renders one camera into its target texture now")       \
    X(int32_t, camera_math, (JageWorld* world, uint64_t camera, uint32_t op, const float* in, float* out), "JAGE_CAMERA_* with the camera's target size; 0 without a camera") \
    X(uint64_t, camera_main, (JageWorld* world), "the enabled main camera with the highest priority, 0 for none")           \
    X(int32_t, renderer_bounds, (JageWorld* world, uint64_t entity, float* out), "the world bounds (min, max) of an entity's mesh renderer") \
    X(uint64_t, material_create, (const char* shader, uint32_t length, uint64_t from), "a runtime material of a library shader, or a copy of the material from") \
    X(void, material_destroy, (uint64_t material), "releases a runtime material")                                            \
    X(int32_t, material_asset_bind, (uint64_t asset), "binds a material asset of the project by its id, so renderers and copies can use it; 0 when it does not load or, in a run that loads beside its frames, comes later") \
    X(int32_t, material_set, (uint64_t material, uint32_t kind, const char* name, uint32_t length, const float* value), "a float, colour or vector property; 0 when the shader has none") \
    X(int32_t, material_get, (uint64_t material, uint32_t kind, const char* name, uint32_t length, float* out), "reads a property; 0 when the shader has none") \
    X(int32_t, material_set_texture, (uint64_t material, const char* slot, uint32_t length, uint64_t texture), "a texture slot (a runtime, render or asset texture; 0 clears)") \
    X(int32_t, material_keyword, (uint64_t material, const char* keyword, uint32_t length, int32_t on), "sets a keyword (on 0 or 1) or reads it (on -1)") \
    X(int32_t, material_set_queue, (uint64_t material, int32_t queue), "the render queue, -1 for the shader's")                \
    X(uint64_t, material_instance, (JageWorld* world, uint64_t entity), "the entity's own copy of its material (renderer.material)") \
    X(uint32_t, particles_emit, (JageWorld* world, uint64_t entity, const float* values, uint32_t flags, uint32_t count), "Emit: count particles, values (position, velocity, size, lifetime, colour, rotation: 13 floats) as JAGE_EMIT_* flags say; with JAGE_EMIT_BURST the emitter's bursts scaled by a speed and a size (values 13 and 14 of 15), its children's too with JAGE_EMIT_CHILDREN, and at a point along a normal with JAGE_EMIT_POSITION; the particles made") \
    X(int32_t, particles_control, (JageWorld* world, uint64_t entity, uint32_t op, uint32_t with_children, float seconds), "JAGE_PARTICLES_*: play, stop, stop and clear, clear, pause, simulate from the start or on by seconds (0 without a ParticleEmitter); the world's collision decals off, on, cleared, counted") \
    X(int32_t, particles_state, (JageWorld* world, uint64_t entity, float* out), "time, elapsed, particles, emitting, paused, playing, on the GPU path, seed (uint32 bits) into out[8]; 0 without a ParticleEmitter") \
    X(int32_t, render_set_global, (const char* name, uint32_t length, const float* value), "a global shader vector the materials read") \
    X(int64_t, profile_value, (const char* name, uint32_t length, uint32_t kind), "the newest value of a profiler counter or zone duration in ns (JAGE_PROFILE_*); -1 when none was recorded") \
    X(uint32_t, profile_names, (char* out, uint32_t capacity), "the zone and counter names recorded so far, one per line; the length the text needs") \
    X(void*, cmd_set_in_place, (JageCommands* commands, uint64_t entity, uint64_t type), "records a value set at playback and returns it to fill until then; null for a type without buffers") \
    X(void, pack_key_provider, (JagePackKeyFn provider, void* user), "the game's keys of encrypted packs, asked once per pack on first use; null removes it") \
    X(int32_t, render_set_global_vectors, (const char* name, uint32_t length, const float* values, uint32_t count), "a global shader array of count float4 values the materials read") \
    X(int32_t, render_set_global_texture, (const char* name, uint32_t length, uint64_t texture), "a global shader texture (a runtime, render or asset texture; 0 clears)") \
    X(uint32_t, camera_rendered, (uint64_t* out, uint32_t capacity), "the cameras the frames rendered by themselves since the last call, in order; their count") \
    X(uint32_t, shader_find, (const char* name, uint32_t length, char* out, uint32_t capacity), "a shader by its Universal Render Pipeline or library name: 1 found, 0 none; out the name it goes by") \
    X(uint32_t, material_shader, (uint64_t material, char* out, uint32_t capacity), "the name of a runtime or asset material's shader as shader_find knows it; the length, 0 for none") \
    X(int32_t, shader_error, (const char* name, uint32_t length, char* out, uint32_t capacity), "1 when no shader has the name (out the error), 0 for a library shader, which compiles with the engine") \
    X(int32_t, volume_profile_bind, (uint64_t id, const char* json, uint32_t length), "a volume profile made in code (jage-volume-profile JSON) under a runtime id a Volume's profile names; 0 when it does not parse")

/* Replication (manual chapter 27): networked worlds, ghost prefabs, inputs, events, relevancy, lag compensation. A build without the
   replication library answers 0. Endpoints are text: "udp://host:port" (port 0 picks one) or "loopback". */
#define JAGE_ABI_NET(X)                                                                                                     \
    X(JageSim*, net_world_create, (uint32_t role, const char* name, uint32_t length, uint32_t hz), "a networked world (role 1 server, 2 client, 3 thin client) and its simulation, updated by net_update; null when refused") \
    X(void, net_world_destroy, (JageSim* sim), "ends a networked world from net_world_create; its connections close") \
    X(uint32_t, net_world_role, (JageWorld* world), "0 for a world that does not replicate, else its role") \
    X(uint32_t, net_listen, (JageWorld* world, const char* endpoint, uint32_t length), "a server listens on an endpoint; the port it got (1 for loopback), 0 when refused") \
    X(int32_t, net_connect, (JageWorld* world, const char* endpoint, uint32_t length), "a client connects to a server of this process's token issuer (a local host); 0 when refused") \
    X(int32_t, net_connect_token, (JageWorld* world, const uint8_t* token, uint32_t length), "a client connects over UDP with a connect token of the account service; 0 when refused") \
    X(void, net_disconnect, (JageWorld* world), "a client closes its connection cleanly") \
    X(void, net_receive, (JageWorld* world), "the transport of a world's session receives and sends now, without a step") \
    X(void, net_update, (int64_t now_ns), "steps every networked world as its clock asks; the hosts call it at each frame's end; now_ns is a time of the process's one stepper (Jage.Testing's Frames in a frame test), 0 names none and the worlds update on the current reading (the host or monotonic clock until a time was stepped); a time below the newest starts a new base, from which the network clock goes on without running back (one Info line), a time above it moves the clock forward by the difference; a step back within 16 named times of the one before writes no line and is counted; a second stepper (the other caller's times coming back just past the step back's start, or a step back to just above the time before a jump) is one Warning, its later step backs are counted, and the counts are named in one Info line each when the last networked world ends") \
    X(int32_t, net_register_prefab, (JageWorld* world, uint64_t prefab, const char* name, uint32_t length, uint32_t mode, float importance), "a ghost prefab: the name the server and its clients share; mode bits 0-7 the default (0 interpolated, 1 predicted, 2 owner predicted), bits 8-10 the supported modes (0: all); 0 when refused") \
    X(uint64_t, net_spawn, (JageWorld* world, uint64_t type, int32_t owner), "server: a ghost of a registered prefab's name hash, owned by a connection id (0: the server); client: a predicted spawn the server's ghost takes over") \
    X(void, net_register_input, (uint64_t type), "a component that holds a connection's input of each tick") \
    X(void, net_register_event, (uint64_t type, uint32_t routes), "a component that travels as an event entity: 1 to the server, 2 to the clients") \
    X(int32_t, net_send_event, (JageWorld* world, uint64_t type, const void* value, uint64_t connection, int32_t reliable), "a typed event along its schema route: server to a connection entity or (0) every one, client to the server; 0 when the route forbids it") \
    X(uint32_t, net_received_count, (JageWorld* world), "the typed events received this tick") \
    X(uint64_t, net_received, (JageWorld* world, uint32_t index, void* value, uint32_t size, uint64_t* connection), "a received typed event: its type, its value into value, the sending connection entity") \
    X(uint32_t, net_input_count, (JageWorld* world, uint64_t entity, uint64_t type), "the entries of an entity's input history") \
    X(int32_t, net_input_entry, (JageWorld* world, uint64_t entity, uint64_t type, uint32_t index, uint32_t* tick, void* value), "an entry of the history by index, oldest first, press counts as running totals; 0 past the end") \
    X(int32_t, net_input_at, (JageWorld* world, uint64_t entity, uint64_t type, uint32_t tick, uint32_t* found, void* value), "the newest entry at or before a tick; 0 when none") \
    X(int32_t, net_input_set, (JageWorld* world, uint64_t entity, uint64_t type, uint32_t tick, const void* value), "adds the entry of a tick or replaces it (the history appears on first use); 0 when refused") \
    X(int32_t, net_relevancy, (JageWorld* world, uint32_t op, int32_t connection, int32_t ghost), "server: the relevancy set, op 0 clear, 1 add, 2 remove, 3 contains") \
    X(uint32_t, net_remote_address, (JageWorld* world, uint32_t slot, char* out, uint32_t capacity), "server: the address of the connection in a transport slot as text") \
    X(int32_t, net_raycast, (JageWorld* world, uint32_t tick, const float* origin, const float* direction, float max_distance, uint64_t ignore, uint64_t* hit, float* distance), "server: lag compensation, the nearest ghost a ray hits as the world stood at a tick") \
    X(uint32_t, net_view_tick, (JageWorld* world, uint64_t shooter), "server: the tick the client driving an entity saw, clamped to the history") \
    X(uint32_t, net_stats, (JageWorld* world, char* out, uint32_t capacity), "the replication stats of a world as JSON; the length the text needs") \
    X(int32_t, net_host, (JageWorld* world, const char* name, uint32_t length), "a server world becomes a hosted one (manual 29): approval, admission requests, NetServerInfo, NetListening; 0 for a client") \
    X(int32_t, net_join, (JageWorld* world), "a client world becomes a joined one (manual 29): in game once welcomed, its own player actor as command target; deferred to the end of the step when called from a main-thread system of that world, refused with an error if it cannot be deferred; 0 for a server") \
    X(int32_t, net_require_approval, (JageWorld* world, int32_t on), "server: nothing streams to a connection before the game adds NetApproved; 0 when no server")

/* Persistence (manual chapter 33): the key-value store, save records and slots, content patches, hosted servers.
   A build without the persistence library answers 0. Requests and answers are JSON text; an answer's full length comes back. */
#define JAGE_ABI_PERSIST(X)                                                                                                 \
    X(uint64_t, kv_open, (const char* path, uint32_t length), "opens a durable key-value store in a folder; a handle, 0 when refused") \
    X(void, kv_close, (uint64_t store), "closes a store")                                                                     \
    X(int64_t, kv_get, (uint64_t store, const char* key, uint32_t key_length, char* out, uint32_t capacity), "a value into out; its full length, -1 when the key is absent, -2 when the value could not be copied") \
    X(int32_t, kv_put, (uint64_t store, const char* key, uint32_t key_length, const char* value, uint32_t value_length), "stores a value durably; 0 when refused") \
    X(int32_t, kv_erase, (uint64_t store, const char* key, uint32_t key_length), "removes a key durably; 0 when refused") \
    X(uint32_t, kv_keys, (uint64_t store, const char* prefix, uint32_t length, char* out, uint32_t capacity), "the keys under a prefix, one per line; the length the text needs") \
    X(uint32_t, save_capture, (JageWorld* world, uint64_t entity, char* out, uint32_t capacity), "an entity's save record (its persistent components with their schema versions) as JSON; the length it needs") \
    X(int32_t, save_apply, (JageWorld* world, uint64_t entity, const char* record, uint32_t length), "migrates a save record to this build and writes it onto an entity; 0 when it does not load (the reason in the log)") \
    X(uint32_t, save_request, (const char* request, uint32_t length, char* out, uint32_t capacity), "the save model on a store (JSON: store, op save, quicksave, autosave, load, list, remove, guard, tick, options); the answer's length") \

/* Content releases of the player's streamed world (manual chapter 33, "Content patches on the client"). JSON as the persistence calls;
   a build without the persistence library or a run without a streamed built world answers 0. */
#define JAGE_ABI_UPDATES(X)                                                                                                 \
    X(uint32_t, updates_request, (const char* request, uint32_t length, char* out, uint32_t capacity), "the player's content release (JSON: op status, check, apply): its state, build, sequence, world version and each chunk's release; the answer's length")

/* CSG (manual chapter 34): CsgBody operations, reset, the system step, events and state as JSON. Shapes as kind, size (x, y, z),
   segments and a mesh asset id; poses as twelve floats, the three axis columns and the origin. A build without jage_csg answers 0. */
#define JAGE_ABI_CSG(X)                                                                                                     \
    X(uint32_t, csg_carve, (JageWorld* world, uint64_t body, uint32_t op, uint32_t kind, float sx, float sy, float sz, uint32_t segments, uint64_t mesh, const float* pose), "queues a union (0), subtract (1) or intersect (2) of a shape posed in world space on a CsgBody; the operation's sequence, 0 when the entity is no body") \
    X(int32_t, csg_reset, (JageWorld* world, uint64_t body), "a CsgBody back to its source, its log cleared; 0 when the entity is no body") \
    X(void, csg_update, (JageWorld* world, int32_t wait), "the CsgBody system now; wait finishes every running operation first") \
    X(uint32_t, csg_events, (JageWorld* world, char* out, uint32_t capacity), "the CsgBody events since the last call as a JSON array (kind carved, emptied or split, body, sequence, op, volume, removed, parts); the length it needs") \
    X(uint32_t, csg_state, (JageWorld* world, uint64_t body, char* out, uint32_t capacity), "a CsgBody's state as JSON (sequence, volume, mass, parts, triangles, hash, collider mode and counts); the length it needs")

/* Physics (manual chapter 35): forces, body state, queries, character moves and contact events. Vectors and points as three floats,
   rotations as four (x, y, z, w). Query flags: 1 statics, 2 kinematics, 4 dynamics, 8 triggers, 16 XY. A build without jage_physics answers 0. */
#define JAGE_ABI_PHYSICS(X)                                                                                                 \
    X(int32_t, physics_force, (JageWorld* world, uint64_t body, uint32_t kind, uint32_t mode, const float* vector, const float* point), "queues a force (kind 0), a force at a world point (1) or a torque (2) in mode Force, Impulse, Acceleration or VelocityChange (0 to 3) for the next step; 0 when the entity has no RigidBody") \
    X(int32_t, physics_state, (JageWorld* world, uint64_t body, float* out), "a body's state into out[22]: motion, mass, centre of mass (3), position (3), rotation (4), linear and angular velocity (3 each), principal inertia (3), sleeping; 0 when the entity has no body") \
    X(void, physics_velocity_at, (JageWorld* world, uint64_t body, const float* point, float* out), "the velocity of the body's material at a world point into out[3]") \
    X(int32_t, physics_raycast, (JageWorld* world, const float* origin, const float* direction, float max_distance, uint32_t layers, uint32_t flags, uint64_t ignore, uint64_t* hit_entities, float* hit_values), "the nearest hit: the collider's and the body's entity into hit_entities[2], distance, point (3) and normal (3) into hit_values[7]; 0 when nothing is hit") \
    X(int32_t, physics_sweep, (JageWorld* world, uint32_t shape, const float* size, const float* rotation, const float* origin, const float* direction, float max_distance, uint32_t layers, uint32_t flags, uint64_t ignore, uint64_t* hit_entities, float* hit_values), "a sphere (0), box (1) or capsule (2) of a size moved along a direction: the first hit as physics_raycast answers it") \
    X(uint32_t, physics_overlap, (JageWorld* world, uint32_t shape, const float* size, const float* rotation, const float* center, uint32_t layers, uint32_t flags, uint64_t ignore, uint64_t* out, uint32_t capacity), "the collider entities a shape overlaps, by id: the count, written up to capacity") \
    X(uint32_t, physics_move, (JageWorld* world, const float* in, uint32_t flags, uint64_t ignore, float* out, uint64_t* ground), "a character move: in[12] position (3), displacement (3), radius, height, max slope in degrees, step height, ground snap, skin; flags 1 sweeps the statics only; out[9] position, ground normal, ground velocity; the body under it into ground; answers 1 when grounded plus 2 when it climbed a step") \
    X(uint32_t, physics_events, (JageWorld* world, char* out, uint32_t capacity), "the contact events since the last call as a JSON array (kind collision_enter, collision_exit, trigger_enter or trigger_exit, a, b, point, normal, speed); the length it needs") \
    X(void, physics_sync, (JageWorld* world), "brings the bodies up to the components now, without a step") \
    X(void, physics_step, (JageWorld* world, float dt), "one physics step now (a simulation steps physics every base step by itself)") \
    X(int32_t, physics_motor_step, (JageWorld* world, uint64_t character, const float* input, uint32_t gait, int32_t jump, float dt), "one character motor step of dt seconds: input[5] stick x, stick y, camera yaw in degrees, speed bonus, jump bonus; gait Idle, Walk, Run or Sprint (0 to 3); 0 when the entity has no Transform and CharacterMotor") \
    X(int32_t, physics_follow_step, (JageWorld* world, uint64_t camera, float dt), "one follow camera step of dt seconds (manual 35, Follow camera); 0 when the entity has no Transform and FollowCamera, no live target or a parent") \
    X(int32_t, physics_set_shape_data, (JageWorld* world, uint64_t entity, const float* points, uint32_t point_count, const uint32_t* indices, uint32_t index_count, const float* heights, uint32_t samples, float spacing), "a Convex, Mesh or Heightfield collider's data from code (three floats per point, samples x samples heights); 0 when the entity is not alive")

/* Splines (manual chapter 36): an entity's Spline as a curve of arc length, and the rotation-minimising frames along it. A frame is its
   position, tangent, normal and binormal as twelve floats. A build without jage_spline answers 0. */
#define JAGE_ABI_SPLINE(X)                                                                                                  \
    X(double, spline_length, (JageWorld* world, uint64_t entity), "the length in metres of the entity's Spline; 0 when it has none") \
    X(int32_t, spline_evaluate, (JageWorld* world, uint64_t entity, double distance, float* out), "the frame at an arc length (clamped to the curve) into out[12]: position, tangent, normal, binormal; 0 when the entity has no Spline") \
    X(uint32_t, spline_frames, (JageWorld* world, uint64_t entity, float step, float* out, uint32_t capacity), "the frames every step metres from the start, the end included, as 13 floats each (distance, then the twelve of spline_evaluate), written up to capacity frames; the count it needs")

/* Water, weather and sky (manual chapters 37 and 38): the water surface over a point from the deterministic sampler buoyancy reads,
   the world's weather resolved at a simulation step and the sky's bodies; the same bits as the C++ API. */
#define JAGE_ABI_WATER(X)                                                                                                   \
    X(int32_t, water_sample, (JageWorld* world, const float* point, uint64_t step, uint32_t base_hz, float* out, uint64_t* surface), "the water surface over a world point at a simulation step into out[7]: height, normal (3), velocity (3); the surface's entity into surface; 0 when there is no water there") \
    X(float, ocean_wave_height, (JageWorld* world, uint64_t step, uint32_t base_hz), "the significant wave height in metres of the world's ocean at a step (the weather applied); 0 without an ocean") \
    X(int32_t, weather_resolve, (JageWorld* world, uint64_t step, uint32_t base_hz, float* out), "the world's weather at a step into out[10]: wind speed, wind direction, gustiness, cloud coverage, cloud density, rain, fog density, cirrus, lighting, transition blend; 0 when the world has no Weather (out holds the defaults)") \
    X(int32_t, weather_resolve_at, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the weather at a world point at a step into out[10] as weather_resolve, the weather zones over the point blended in (manual 38, Weather zones); 0 when the world has no Weather") \
    X(void, weather_wind, (JageWorld* world, uint64_t step, uint32_t base_hz, float* out), "the wind with its gusts at a step in m/s into out[3]") \
    X(int32_t, sky_state, (JageWorld* world, uint64_t step, uint32_t base_hz, float* out), "the sky at a step into out[7]: the hour, the unit direction towards the sun (3) and towards the moon (3); 0 when the world has no Sky")

/* Audio (manual chapter 30): clips, buses, sound groups, voices, music and AudioSource one-shots. A build without the audio library
   (the server profile) answers 0. Clips and voices are 64-bit handles, buses, groups and tracks 32-bit ids; documents are JSON text. */
#define JAGE_AUDIO_CLIP_FRAMES 0u
#define JAGE_AUDIO_CLIP_CHANNELS 1u
#define JAGE_AUDIO_CLIP_RATE 2u
#define JAGE_AUDIO_CLIP_SECONDS 3u
#define JAGE_AUDIO_CLIP_ASSET 4u
#define JAGE_AUDIO_CLIP_RESIDENT 6u /* ready and played from memory */
#define JAGE_AUDIO_CLIP_STATE 5u /* 0 ready, 1 pending on the clip worker, 2 failed */
#define JAGE_AUDIO_VOICE_ACTIVE 0u
#define JAGE_AUDIO_VOICE_VIRTUAL 1u
#define JAGE_AUDIO_VOICE_GAIN 2u
#define JAGE_AUDIO_VOICE_VOLUME_SCALE 3u
#define JAGE_AUDIO_VOICE_PITCH_SCALE 4u
#define JAGE_AUDIO_VOICE_PITCH 5u
#define JAGE_AUDIO_VOICE_TIME 6u
#define JAGE_AUDIO_VOICE_REAL 7u
#define JAGE_AUDIO_VOICE_CLARITY 8u
#define JAGE_AUDIO_VOICE_LOWPASS 9u
#define JAGE_AUDIO_VOICE_STARTED 10u
#define JAGE_AUDIO_VOICE_GROUP 11u
#define JAGE_AUDIO_SET_STOP 0u
#define JAGE_AUDIO_SET_VOLUME_SCALE 1u
#define JAGE_AUDIO_SET_PITCH_SCALE 2u
#define JAGE_AUDIO_SET_POSITION 3u
#define JAGE_AUDIO_SET_SEEK 4u
#define JAGE_AUDIO_BUS_VOLUME 0u
#define JAGE_AUDIO_BUS_MUTE 1u
#define JAGE_AUDIO_BUS_SOLO 2u
#define JAGE_AUDIO_BUS_BYPASS_WINDOW 3u
#define JAGE_AUDIO_CONTROL_STOP_ALL 0u
#define JAGE_AUDIO_CONTROL_MAX_VOICES 1u
#define JAGE_AUDIO_CONTROL_REAL_VOICES 2u
#define JAGE_AUDIO_CONTROL_PAUSE 3u
#define JAGE_AUDIO_CONTROL_TIME 4u
#define JAGE_AUDIO_CONTROL_POOL 5u
#define JAGE_AUDIO_CONTROL_ROLL 6u       /* a fixed roll in 0..1 for every variation, pitch and volume pick; negative: random again */
#define JAGE_AUDIO_CONTROL_GROUP_VOICES 7u
#define JAGE_AUDIO_CONTROL_USER_SERIAL 8u
#define JAGE_AUDIO_CONTROL_RESET_USER 9u
#define JAGE_AUDIO_CONTROL_RESET 10u
#define JAGE_AUDIO_CONTROL_FRAME 11u     /* runs the director's frame with value seconds (a host or test of its own) */
#define JAGE_AUDIO_CONTROL_DSP_TIME 12u  /* seconds of output the mixer rendered (AudioSettings.dspTime) */
#define JAGE_AUDIO_CONTROL_RATE 13u
#define JAGE_AUDIO_CONTROL_LISTENER_VOLUME 14u  /* global listener volume setting, multiplied by the active AudioListener volume; sets it when value >= 0 */
#define JAGE_AUDIO_CONTROL_STOP_GROUP 15u  /* stops every voice of the group id in value; returns the number stopped */
#define JAGE_AUDIO_CONTROL_CHANNELS 16u  /* the mixer's channels: 1, 2, 4, 6 (5.1) or 8 (7.1), 0 while no output runs */
#define JAGE_AUDIO_CONTROL_OBJECTS 17u   /* voices at the object renderer now */
#define JAGE_AUDIO_CONTROL_OBJECT_PLACES 18u  /* the object renderer's voices at once, 0 without one */
#define JAGE_AUDIO_CONTROL_HEAD_TRACKED 19u
#define JAGE_AUDIO_MUSIC_PLAY 0u
#define JAGE_AUDIO_MUSIC_STOP 1u
#define JAGE_AUDIO_MUSIC_STOP_NOW 2u
#define JAGE_AUDIO_MUSIC_STEM 3u         /* a: 1 audible, 0 silent; b: fade seconds */
#define JAGE_AUDIO_MUSIC_STEM_GAIN 4u
#define JAGE_AUDIO_MUSIC_STEM_FADE 5u
#define JAGE_AUDIO_MUSIC_STEM_TIME 6u
#define JAGE_AUDIO_MUSIC_STEM_PLAYING 7u
#define JAGE_AUDIO_MUSIC_CURRENT 8u
#define JAGE_AUDIO_MUSIC_FADING 9u
#define JAGE_AUDIO_MUSIC_STEMS 10u       /* stems of every live track */
#define JAGE_AUDIO_MUSIC_CURRENT_STEMS 11u
#define JAGE_AUDIO_MUSIC_NEXT 12u
#define JAGE_AUDIO_MUSIC_CANCEL 13u       /* the transition that waits */
#define JAGE_AUDIO_MUSIC_BAR 14u          /* from 1; 0 before bar 1 or without a tempo */
#define JAGE_AUDIO_MUSIC_BEAT 15u
#define JAGE_AUDIO_MUSIC_PHASE 16u        /* 0 to 1 through the beat */
#define JAGE_AUDIO_MUSIC_SECONDS 17u      /* into the clip */
#define JAGE_AUDIO_MUSIC_TRANSITION 18u   /* 1 while one waits */
#define JAGE_AUDIO_MUSIC_UNTIL 19u        /* seconds to it, -1 while its place is not known */
#define JAGE_AUDIO_MUSIC_EVENTS 20u       /* a: 1 keeps the events for audio_music_events, 0 ends it */
#define JAGE_AUDIO_LINE_STOP 0u          /* a voice-over line, audio_line's what */
#define JAGE_AUDIO_LINE_STOP_ALL 1u
#define JAGE_AUDIO_LINE_STATE 2u         /* out[4]: seconds, length, 1 once it started, 1 when it is read only */
#define JAGE_AUDIO_LINE_VISEMES 3u       /* out[15]: the mouth shapes' weights */
#define JAGE_AUDIO_LINE_EVENTS 4u        /* line 1 keeps the events for audio_lines, 0 ends it */
#define JAGE_AUDIO_LINE_OF 5u            /* returns what the entity says now, 0 nothing */
#define JAGE_AUDIO_PARAM_VALUE 0u        /* the last target set */
#define JAGE_AUDIO_PARAM_MIXER 1u        /* where the mixer's ramp stood at its last block */
#define JAGE_AUDIO_PARAM_MIN 2u
#define JAGE_AUDIO_PARAM_MAX 3u
#define JAGE_AUDIO_PARAM_DEFAULT 4u
#define JAGE_ABI_AUDIO_CONSTANTS(X) X(JAGE_AUDIO_CLIP_FRAMES) X(JAGE_AUDIO_CLIP_CHANNELS) X(JAGE_AUDIO_CLIP_RATE) X(JAGE_AUDIO_CLIP_SECONDS) X(JAGE_AUDIO_CLIP_ASSET) X(JAGE_AUDIO_CLIP_STATE) X(JAGE_AUDIO_CLIP_RESIDENT) X(JAGE_AUDIO_VOICE_ACTIVE) X(JAGE_AUDIO_VOICE_VIRTUAL) X(JAGE_AUDIO_VOICE_GAIN) X(JAGE_AUDIO_VOICE_VOLUME_SCALE) X(JAGE_AUDIO_VOICE_PITCH_SCALE) X(JAGE_AUDIO_VOICE_PITCH) X(JAGE_AUDIO_VOICE_TIME) X(JAGE_AUDIO_VOICE_REAL) X(JAGE_AUDIO_VOICE_CLARITY) X(JAGE_AUDIO_VOICE_LOWPASS) X(JAGE_AUDIO_VOICE_STARTED) X(JAGE_AUDIO_VOICE_GROUP) X(JAGE_AUDIO_SET_STOP) X(JAGE_AUDIO_SET_VOLUME_SCALE) X(JAGE_AUDIO_SET_PITCH_SCALE) X(JAGE_AUDIO_SET_POSITION) X(JAGE_AUDIO_SET_SEEK) X(JAGE_AUDIO_BUS_VOLUME) X(JAGE_AUDIO_BUS_MUTE) X(JAGE_AUDIO_BUS_SOLO) X(JAGE_AUDIO_BUS_BYPASS_WINDOW) X(JAGE_AUDIO_CONTROL_STOP_ALL) X(JAGE_AUDIO_CONTROL_MAX_VOICES) X(JAGE_AUDIO_CONTROL_REAL_VOICES) X(JAGE_AUDIO_CONTROL_PAUSE) X(JAGE_AUDIO_CONTROL_TIME) X(JAGE_AUDIO_CONTROL_POOL) X(JAGE_AUDIO_CONTROL_ROLL) X(JAGE_AUDIO_CONTROL_GROUP_VOICES) X(JAGE_AUDIO_CONTROL_USER_SERIAL) X(JAGE_AUDIO_CONTROL_RESET_USER) X(JAGE_AUDIO_CONTROL_RESET) X(JAGE_AUDIO_CONTROL_FRAME) X(JAGE_AUDIO_CONTROL_DSP_TIME) X(JAGE_AUDIO_CONTROL_RATE) X(JAGE_AUDIO_CONTROL_LISTENER_VOLUME) X(JAGE_AUDIO_CONTROL_STOP_GROUP) X(JAGE_AUDIO_CONTROL_CHANNELS) X(JAGE_AUDIO_CONTROL_OBJECTS) X(JAGE_AUDIO_CONTROL_OBJECT_PLACES) X(JAGE_AUDIO_CONTROL_HEAD_TRACKED) X(JAGE_AUDIO_MUSIC_PLAY) X(JAGE_AUDIO_MUSIC_STOP) X(JAGE_AUDIO_MUSIC_STOP_NOW) X(JAGE_AUDIO_MUSIC_STEM) X(JAGE_AUDIO_MUSIC_STEM_GAIN) X(JAGE_AUDIO_MUSIC_STEM_FADE) X(JAGE_AUDIO_MUSIC_STEM_TIME) X(JAGE_AUDIO_MUSIC_STEM_PLAYING) X(JAGE_AUDIO_MUSIC_CURRENT) X(JAGE_AUDIO_MUSIC_FADING) X(JAGE_AUDIO_MUSIC_STEMS) X(JAGE_AUDIO_MUSIC_CURRENT_STEMS) X(JAGE_AUDIO_MUSIC_NEXT) X(JAGE_AUDIO_MUSIC_CANCEL) X(JAGE_AUDIO_MUSIC_BAR) X(JAGE_AUDIO_MUSIC_BEAT) X(JAGE_AUDIO_MUSIC_PHASE) X(JAGE_AUDIO_MUSIC_SECONDS) X(JAGE_AUDIO_MUSIC_TRANSITION) X(JAGE_AUDIO_MUSIC_UNTIL) X(JAGE_AUDIO_MUSIC_EVENTS) X(JAGE_AUDIO_LINE_STOP) X(JAGE_AUDIO_LINE_STOP_ALL) X(JAGE_AUDIO_LINE_STATE) X(JAGE_AUDIO_LINE_VISEMES) X(JAGE_AUDIO_LINE_EVENTS) X(JAGE_AUDIO_LINE_OF) X(JAGE_AUDIO_PARAM_VALUE) X(JAGE_AUDIO_PARAM_MIXER) X(JAGE_AUDIO_PARAM_MIN) X(JAGE_AUDIO_PARAM_MAX) X(JAGE_AUDIO_PARAM_DEFAULT)
#define JAGE_ABI_AUDIO(X)                                                                                                   \
    X(uint32_t, audio_available, (void), "1 when the build carries audio; starts the engine on its default device")         \
    X(uint64_t, audio_clip_load, (uint64_t asset), "a project audio clip handle, possibly pending in a live frame, or 0 on refusal") \
    X(uint64_t, audio_clip_create, (const char* name, uint32_t length, uint32_t frames, uint32_t channels, uint32_t rate, int32_t stream), "a silent float clip to fill (AudioClip.Create)") \
    X(int32_t, audio_clip_data, (uint64_t clip, int32_t write, float* data, uint32_t offset, uint32_t frames), "writes (1) or reads (0) interleaved frames from an offset (SetData, GetData)") \
    X(double, audio_clip_info, (uint64_t clip, uint32_t what), "frames, channels, rate and seconds (immediate for built and imported assets, zero for an unknown file until read), asset id (exact below 2^53, audio_clip_asset whole) or state (0 ready, 1 pending, 2 failed)") \
    X(void, audio_clip_release, (uint64_t clip), "drops the handle; voices playing the clip keep it")                     \
    X(uint32_t, audio_bus, (const char* id, uint32_t length, const char* parent, uint32_t parent_length, float volume), "defines or redefines a bus under a parent (empty: master); its duck rules are cleared") \
    X(int32_t, audio_bus_duck, (uint32_t bus, const char* target, uint32_t length, const float* envelope), "adds a duck rule: duck_to, attack, hold, release") \
    X(int32_t, audio_bus_set, (uint32_t bus, uint32_t what, float value), "volume, mute, solo or loudness window bypass of a bus (JAGE_AUDIO_BUS_*)") \
    X(uint32_t, audio_bus_find, (const char* id, uint32_t length), "a bus by id (master: 0), 0xFFFFFFFF when unknown")         \
    X(float, audio_user_volume, (const char* id, uint32_t length, float value), "a bus id's user volume: sets it when value >= 0, returns it") \
    X(int32_t, audio_mixer, (const char* json, uint32_t length), "loads a mixer document: buses, duck rules, snapshots") \
    X(int32_t, audio_snapshot, (const char* names, uint32_t length, const float* weights, uint32_t count, float seconds), "transitions to snapshots (names one per line) with weights") \
    X(uint32_t, audio_group, (const char* json, uint32_t length), "defines a sound group document; a variation's clip may be \"handle:<n>\"; 0 when invalid") \
    X(uint32_t, audio_group_find, (const char* id, uint32_t length), "a group by id, 0 when none")                      \
    X(uint64_t, audio_play, (uint32_t group, const float* position, float volume_scale, float pitch_scale), "one voice of a group; 0 when the play was refused") \
    X(uint64_t, audio_play_clip, (uint64_t clip, const char* params, uint32_t length, const float* position, float volume_scale, float pitch_scale, double delay), "a clip with playback parameters (JSON), optionally delayed on the mixer clock") \
    X(double, audio_voice_get, (uint64_t voice, uint32_t what), "a voice's state (JAGE_AUDIO_VOICE_*)")                   \
    X(int32_t, audio_voice_set, (uint64_t voice, uint32_t what, const float* value), "stops a voice or sets its scales, position or time (JAGE_AUDIO_SET_*)") \
    X(double, audio_control, (uint32_t what, double value), "engine controls and reads (JAGE_AUDIO_CONTROL_*)")            \
    X(void, audio_listener, (const float* pose, float volume, int32_t present), "the listener: position, rotation (x y z w), velocity") \
    X(uint32_t, audio_track, (const char* json, uint32_t length), "defines a music track document; a stem's clip may be \"handle:<n>\"") \
    X(double, audio_music, (uint32_t what, uint32_t track, const char* stem, uint32_t length, float a, float b), "the music player (JAGE_AUDIO_MUSIC_*)") \
    X(uint64_t, audio_source_play, (JageWorld* world, uint64_t entity, uint64_t clip, float volume_scale, double delay), "a one-shot of a clip with an AudioSource's parameters (PlayOneShot, PlayDelayed with clip 0); it starts at the entity's position of this frame's audio read and follows the entity") \
    X(double, audio_source_state, (JageWorld* world, uint64_t entity, uint32_t what), "an AudioSource's sound: 0 seconds into its clip, 1 playing (or its play request waiting for the next frame)") \
    X(int32_t, audio_source_pause, (JageWorld* world, uint64_t entity, uint32_t op), "Pause (1: keeps the position, 1 when it played), UnPause (0: 1 when a kept position waits for the next play) or Stop (2: drops it)") \
    X(uint32_t, audio_stats, (char* out, uint32_t capacity), "the engine's stats and buses as JSON; the length the text needs")
/* Audio parameters (manual chapter 30, "Parameters"): named values with a range that sound groups' curves and weighted snapshots
   follow, the weather's (weather.*, sea.*) set by the engine at the listener, a game's own defined here. A build without audio answers 0. */
#define JAGE_ABI_AUDIO_PARAMETERS(X)                                                                                        \
    X(int32_t, audio_parameter_define, (const char* name, uint32_t length, float min, float max, float value), "defines a parameter with its range and default (the same name: both again, a weather parameter's stay the engine's); its id, -1 when refused (64 parameters)") \
    X(int32_t, audio_parameter_set, (const char* name, uint32_t length, float value, float seconds), "a parameter's target, clamped to its range, reached seconds from now on the mixer's clock (0: by the next block's end); 0 when unknown") \
    X(double, audio_parameter_get, (const char* name, uint32_t length, uint32_t what), "a parameter's value, mixer value, minimum, maximum or default (JAGE_AUDIO_PARAM_*); NaN when unknown") \
    X(uint32_t, audio_parameters, (char* out, uint32_t capacity), "every parameter as JSON: name, range, default, value, mixer value, weather; the length the text needs")
/* Draws without entities, packed vertex streams and draw buffers (manual chapter 15, "Draws without entities" and "Runtime meshes").
   A build without the renderer answers 0. */
#define JAGE_ABI_DRAWS(X)                                                                                                   \
    X(int32_t, mesh_set_vertex_stream, (uint64_t mesh, const uint8_t* layout, uint32_t elements, const void* data, uint32_t vertex_count, uint32_t bytes), "a packed mesh's interleaved vertex stream: `elements` triples of attribute, format and dimension (the VertexAttribute and VertexFormat values), then the vertices as the GPU reads them; 0 when refused") \
    X(int32_t, mesh_release, (uint64_t mesh), "the mesh's next upload drops its CPU copy; 0 for an unknown mesh") \
    X(uint64_t, mesh_submesh, (uint64_t mesh, uint32_t submesh), "the id a MeshRenderer or a draw names for a submesh of a runtime mesh; submesh 0 is the mesh") \
    X(void, draw_mesh, (const JageDrawParams* params, const float* worlds, uint32_t count, const uint32_t* user_values), "draws without entities in the frame that follows: `count` column-major world matrices, a user value each or null") \
    X(int32_t, draw_mesh_indirect, (const JageDrawParams* params, uint64_t buffer, const uint32_t* commands, uint32_t count, const float* world, const float* bounds), "an indirect draw in the frame that follows: `count` commands of five words (index count, instance count, first index, base vertex, first instance); the material's shader graph places the instances from the buffer; world null is the identity; bounds null or six floats a command (world min, max) that cull it on its own; 0 when refused") \
    X(uint64_t, draw_buffer_create, (const char* name, uint32_t length, uint32_t count, uint32_t stride), "a buffer of `count` elements of `stride` bytes for indirect draws; 0 when refused or without a renderer") \
    X(int32_t, draw_buffer_set, (uint64_t buffer, uint32_t first, const void* data, uint32_t bytes), "writes whole elements from element `first` on; 0 when they do not fit") \
    X(void, draw_buffer_destroy, (uint64_t buffer), "releases a draw buffer")
/* Animation (manual chapter 32): the Animator controls of an entity's graph. A build without the animation library answers 0.
   Names come in as UTF-8 with a length, or (name null) as the CRC-32 (ISO-HDLC) of the UTF-8 name or full path. */
#define JAGE_ABI_ANIM(X)                                                                                                    \
    X(int32_t, anim_parameter, (JageWorld* world, uint64_t entity, const char* name, uint32_t length, uint32_t hash), "the index of a parameter of the animator's graph; -1 when it has none") \
    X(int32_t, anim_set, (JageWorld* world, uint64_t entity, int32_t index, float value), "sets a parameter (bools and triggers 0 or 1, ints rounded); 0 when refused") \
    X(float, anim_get, (JageWorld* world, uint64_t entity, int32_t index), "a parameter's value") \
    X(int32_t, anim_play, (JageWorld* world, uint64_t entity, const char* state, uint32_t length, uint32_t hash, int32_t layer, float time, float fade, int32_t fixed), "Play (fade < 0) or CrossFade to a state; time < 0 keeps it; 0 when the state is unknown") \
    X(int32_t, anim_state, (JageWorld* world, uint64_t entity, int32_t layer, int32_t next, uint32_t* hashes, float* values), "the current (next 0) or next state: hashes name, full path, tag, loop; values normalised time, length, speed; 0 when none") \
    X(int32_t, anim_layer, (JageWorld* world, uint64_t entity, const char* name, uint32_t length), "the index of a layer; -1 when none") \
    X(float, anim_layer_weight, (JageWorld* world, uint64_t entity, int32_t layer, float weight), "sets a layer's weight (weight >= 0) and answers it") \
    X(int32_t, anim_in_transition, (JageWorld* world, uint64_t entity, int32_t layer), "1 while the layer crosses between states") \
    X(uint32_t, anim_hash, (const char* text, uint32_t length), "the hash of a state or parameter name, as the calls by hash take it") \
    X(int32_t, anim_bone, (JageWorld* world, uint64_t entity, const char* name, uint32_t length, float* matrix), "the world matrix of a bone of the animator's last pose (16 floats, column-major); 0 when none") \
    X(int32_t, anim_counts, (JageWorld* world, uint64_t entity, uint32_t* counts), "parameters, layers and states of the animator's graph; 0 while it has none") \
    X(uint32_t, anim_parameter_info, (JageWorld* world, uint64_t entity, int32_t index, char* out, uint32_t capacity, uint32_t* type), "a parameter's name (the length it needs) and type value (1 float, 3 int, 4 bool, 9 trigger)") \
    X(int32_t, anim_reset, (JageWorld* world, uint64_t entity), "Animator.Rebind: the default states and parameter values again") \
    X(int32_t, anim_step, (JageWorld* world, uint64_t entity, float dt), "Animator.Update: one step of the state machines by dt seconds now") \
    X(uint32_t, anim_layer_name, (JageWorld* world, uint64_t entity, int32_t layer, char* out, uint32_t capacity), "a layer's name (the length it needs); 0 when none") \
    X(int32_t, anim_has_state, (JageWorld* world, uint64_t entity, int32_t layer, uint32_t hash), "1 when the layer has a state of that name or full path hash") \
    X(uint64_t, anim_bone_entity, (JageWorld* world, uint64_t entity, const char* slot, uint32_t length), "the bone entity an avatar slot (a HumanBone name) or a bone name maps to; 0 when none") \
    X(void, app_hold_splash, (float timeout_seconds), "keeps the splash over the game's frames until app_release_splash or the timeout") \
    X(void, app_release_splash, (void), "ends app_hold_splash: the splash fades into the game's frames") \
    X(void, app_set_loading_progress, (float progress), "the loading screen's bar, 0 to 1; below 0: not known, the bar goes") \
    X(float, app_loading_progress, (void), "what app_set_loading_progress set last; -1 when not set") \
    X(void, app_set_loading_status, (const char* text, uint32_t length), "the loading screen's status line (UTF-8); empty: the engine names its own step") \
    X(uint32_t, app_loading_status, (char* out, uint32_t capacity), "the status line app_set_loading_status set last (the length it needs)") \
    X(int32_t, app_loading_screen_shown, (void), "1 while the host's loading screen is on screen") \
    X(void, scene_load_screen, (JageWorld* world, uint32_t scene), "shows the project's loading screen over the frames until this scene load ends") \
    X(uint32_t, scene_load_held, (JageWorld* world, const char* name, uint32_t length, int32_t single), "loads a scene asynchronously and holds it once prepared (READY) until scene_allow_activation") \
    X(int32_t, scene_allow_activation, (JageWorld* world, uint32_t scene, int32_t allow), "a held load activates at the next frame; 0 holds it again; 0 when no load of it is pending") \
    X(float, scene_progress, (JageWorld* world, uint32_t scene), "0 to 1: a load's preparation to 0.9, READY 0.9, LOADED 1; an unload's share of destroyed entities") \
    X(int32_t, scene_unload_async, (JageWorld* world, uint32_t scene), "takes the scene out of play now (UNLOADING) and destroys its entities over frames") \
    X(uint32_t, scene_events, (JageWorld* world, uint32_t* out, uint32_t capacity), "takes the scene events, four words each (JAGE_SCENE_EVENT_*, scene, previous, single); the events taken, all pending with a null out") \
    X(int32_t, scene_keep_across_loads, (JageWorld* world, uint64_t entity), "moves the entity and every entity below it into the persistent scope") \
    X(uint32_t, scene_release_unused, (JageWorld* world), "counts freed prefab templates, documents and collider meshes, including templates made from code. Live copies retain their assets. The renderer frees unused assets at its next frame") \
    X(int32_t, app_hidden, (void), "1 while the game's frames run hidden under the start's splash, from its load to the fade's start")

/* Phone AR (manual chapter 40): the world's session that its ArSession entity drives. Poses are seven floats, position then rotation
   (x, y, z, w), in the AR world (right-handed, +y up, metres); screen points are pixels of the view, origin top-left. Without a session: 0. */
#define JAGE_ABI_AR(X)                                                                                                      \
    X(int32_t, ar_frame, (JageWorld* world, int64_t* stamps, float* out), "the session's frame: stamps[4] frame count, capture time in ns, background buffer number, background buffer format; out[41] camera pose (7), lens scale x, scale y, offset x, offset y (4), intrinsics fx, fy, cx, cy, width, height (6), light valid, intensity, correction r g b (5), thermal status, headroom (2), tracking, failure, view width, view height, session state, new image (6), background valid, width, height, texture coordinates of the view's top-left, top-right, bottom-left, bottom-right (11); 0 without a session") \
    X(int32_t, ar_projection, (JageWorld* world, float near_plane, float far_plane, float* out), "the frame's projection into out[16], column-major with clip depth 0..1; 0 without a session") \
    X(uint32_t, ar_hit_test, (JageWorld* world, float x, float y, float* out, uint64_t* ids, uint32_t capacity), "the hits at a screen point, nearest first: out 8 floats each (pose 7, distance), ids 2 each (kind 0 plane or 1 point, trackable); the count, written up to capacity") \
    X(uint64_t, ar_anchor_entity, (JageWorld* world, uint64_t entity, const float* pose, uint64_t trackable), "anchors an entity at pose[7], riding on the plane trackable when not 0: an ArAnchor and its Transform; the anchor id, 0 when refused") \
    X(int32_t, ar_anchor_release, (JageWorld* world, uint64_t entity), "drops the entity's anchor and its ArAnchor; 0 when it had none") \
    X(uint32_t, ar_planes, (JageWorld* world, float* out, uint64_t* ids, uint32_t capacity), "the planes: out 12 floats each (type, tracking, centre pose 7, extent x, extent z, polygon vertices), ids 2 each (id, subsumed by); the count, written up to capacity") \
    X(uint32_t, ar_plane_polygon, (JageWorld* world, uint64_t plane, float* out, uint32_t capacity), "a plane's polygon as x z pairs in its centre's space, up to capacity vertices; the vertex count, 0 when there is no such plane") \
    X(uint32_t, ar_points, (JageWorld* world, float* out, uint32_t* ids, uint32_t capacity), "the feature points: out 4 floats each (position 3, confidence), their ids; the count, written up to capacity") \
    X(uint32_t, ar_camera_image, (JageWorld* world, uint8_t* out, uint32_t capacity, uint32_t* size), "the frame's luminance plane with packed rows into out when it fits, from any thread, size[2] width and height; the bytes it needs, 0 when the frame has none") \
    X(uint32_t, ar_camera_configs, (JageWorld* world, uint32_t* out, uint32_t capacity), "the backend's camera configs, 7 values each (image width, height, texture width, height, min fps, max fps, facing); the count, written up to capacity") \
    X(int32_t, ar_capture, (JageWorld* world, const char* path, uint32_t length, uint32_t flags), "starts streaming the session into a recording file (flags bits 0-1: images 0 none, 1 full, 2 half; bit 2: the mapping capture, frames and detections only; bits 8-31: every k-th frame's image), or with an empty path ends the capture; 0 when refused")

/* Phone AR rows appended after the first AR group (manual chapter 40), so every older row keeps its offset. */
#define JAGE_ABI_AR_APPENDED(X) \
    X(uint32_t, ar_observations, (JageWorld* world, float* out, int64_t* stamps, uint32_t capacity), "the markers the world's tracker delivered at the last step: out 10 floats each (four corners x y in image pixels, margin, hamming), stamps 3 each (frame capture time, frame index, id with bit 32 set when found in a region); the count, written up to capacity") \
    X(uint32_t, ar_camera_configs_stabilization, (JageWorld* world, uint32_t* out, uint32_t capacity), "the backend's camera configs, 8 values each (ar_camera_configs' 7, then 1 when it offers image stabilisation); the count, written up to capacity")

#define JAGE_ABI_TOUCH(X) \
    X(uint32_t, input_touch_count, (void), "contacts of this frame, including a held left mouse button and terminal contacts") \
    X(int32_t, input_touch_at, (uint32_t index, JageTouchState* out), "contact by index in begin order; 0 past the end") \
    X(int32_t, input_touch_by_id, (uint64_t id, JageTouchState* out), "contact by stable id; 0 when absent") \
    X(void, input_inject_touch, (uint32_t id, uint32_t phase, float x, float y), "injects a contact in pixels: 0 began, 1 moved, 2 ended, 3 cancelled")

/* Runtime rows appended after the AR group, so every older row keeps its offset. */
#define JAGE_ABI_RUNTIME_APPENDED(X) \
    X(uint32_t, jobs_current_worker, (void), "the job worker the calling thread is: 0 the main thread, 0xFFFFFFFF a thread the job system did not start (Task.Run, an own thread)")

/* Precision rows appended after the runtime group, so every older row keeps its offset. */
#define JAGE_ABI_PRECISION_APPENDED(X) \
    X(uint64_t, audio_clip_asset, (uint64_t clip), "the clip's 64-bit asset id, whole (audio_clip_info's double holds 53 bits); a created clip's runtime asset id while its handle lives") \
    X(int32_t, capture_record_rate, (const char* name, uint32_t length, const uint32_t* params, uint32_t flags), "capture_record with params[5]: width, height, fps, bitrate, fps denominator (60000 over 1001: 59.94)") \
    X(uint32_t, capture_state_rate, (uint32_t* out), "capture_state with out[7]: the six and the fps denominator") \
    X(double, anim_state_time, (JageWorld* world, uint64_t entity, int32_t layer, int32_t next), "the current (next 0) or next state's normalised time as whole loops plus the fraction in double; 0 when none")

/* Player rows appended after the table's end, so every older row keeps its offset. */
#define JAGE_ABI_PLAYER_APPENDED(X) \
    X(void, script_fault, (JageSim* sim, uint32_t system, const char* text, uint32_t length), "game code threw into the engine, the line alone; the shipped row, new code calls script_fault_emit; system UINT32_MAX when none")

/* AR route rows appended after the table's end (manual chapter 40), so every older row keeps its offset. */
#define JAGE_ABI_AR_ROUTE(X) \
    X(int32_t, ar_route_progress, (JageWorld* world, double* out), "the route's track (manual 40, Track and stations): out[5] progress in metres, track length, the camera's distance from the track, lap, 1 when on the track at the last step; 0 while the route has no track") \
    X(uint32_t, ar_route_events, (JageWorld* world, double* progress, uint64_t* words, uint32_t capacity), "takes the station events since the last take, oldest first: progress 1 each, words 3 each (station entity, kind 0 entered 1 left 2 skipped plus 256 when late plus the lap shifted by 32, frame time in ns); the events taken, all pending with a null out")

/* System text-to-speech (manual chapter 04, "Text to speech"): the consumer's calls on the frame thread, events taken at frame end.
   Results JAGE_TTS_OK ...; event kinds JAGE_TTS_EVENT_*; failures JAGE_TTS_FAILURE_*. */
#define JAGE_ABI_SPEECH(X) \
    X(void, tts_select, (uint32_t backend), "0 system, 1 null; open utterances of the old backend end with Stopped") \
    X(uint32_t, tts_state, (uint32_t* out), "JAGE_TTS_STATE_*; out[5]: word events, pause kind (JAGE_TTS_PAUSE_*), 1 while an utterance is open, 1 while paused by the events taken, 1 while a voice warms") \
    X(uint32_t, tts_text_snapshot, (uint32_t which, char** text), "JAGE_TTS_TEXT_BACKEND, _REASON, or _VOICES as id, name, language, quality, network lines separated by tabs; exact bytes, free text with memory_free") \
    X(int32_t, tts_speak, (const char* text, uint32_t length, const char* language, uint32_t language_length, const char* voice, uint32_t voice_length, const float* params, uint32_t flags, uint64_t* id), "params[3] rate 0.5 to 2, pitch 0.5 to 2, volume 0 to 1; flags JAGE_TTS_INTERRUPT; the utterance's id into id; JAGE_TTS_OK or why it was refused") \
    X(int32_t, tts_control, (uint32_t op), "JAGE_TTS_STOP, _PAUSE or _RESUME; JAGE_TTS_OK or JAGE_TTS_NOT_SPEAKING") \
    X(void, tts_prepare, (const char* language, uint32_t language_length, const char* voice, uint32_t voice_length), "starts the backend, retries an unavailable one and warms the voice the rule picks for voice or language (both empty: the default)") \
    X(uint32_t, tts_event, (uint32_t* kind, uint64_t* id, uint32_t* range, char* reason, uint32_t capacity), "the oldest event: kind, id, range[5] UTF-8 offset and length, UTF-16 offset and length, failure; a Failed reason into reason when it fits, and then it is taken; 1 plus the reason's length, 0 when none") \
    X(int32_t, tts_has_voice, (const char* language, uint32_t length), "1 when a voice of the ready snapshot matches the language by the engine's rule, 0 when none does, -1 while not ready") \
    X(int32_t, tts_null, (uint32_t op, uint32_t arg, const char* text, uint32_t length), "the null backend's script: JAGE_TTS_NULL_CONFIGURE (arg JAGE_TTS_NULL_* bits), _SET_READY, _STEP, _FAIL with text, _SET_UNAVAILABLE with text; 1 when it acted")

/* Connect tokens issued in this process (manual 29, "Tickets"), appended after the font group. */
#define JAGE_ABI_NET_TOKENS(X) \
    X(int32_t, net_issue_token, (const char* endpoint, uint32_t length, const uint64_t* claims, uint32_t expire_seconds, const uint8_t* key, uint32_t key_id, uint8_t* out, uint32_t capacity), "a connect token for the server at a udp://host:port endpoint with claims[3] (account, character, flags: bit 0 a game master), valid for expire_seconds (0: 300, at most 3600), sealed with key[32] under key_id or, with a null key, with JAGE_TOKEN_KEY under JAGE_TOKEN_KEY_ID (1 when unset); 1 with its 1024 bytes in out, 0 when refused (the reason is emitted as an Error)")

/* Runtime render overrides, texture blit, JPEG encoding, presented-frame capture, material queue read, render texture resize and release (manual chapter 15), appended after the connect tokens. */
#define JAGE_ABI_RENDER_OVERRIDES(X)                                                                                         \
    X(int32_t, renderer_property_block_begin, (JageWorld* world, uint64_t entity, int32_t clear), "starts or clears an entity's copied property override block (clear 1 removes the override and frees the native block); 0 when invalid") \
    X(int32_t, renderer_property_block_set, (JageWorld* world, uint64_t entity, uint32_t kind, const char* name, uint32_t length, const float* values, uint64_t texture), "sets a float (0), color (1), vector (2) or texture (3) override on an entity's copied property block") \
    X(uint64_t, renderer_property_block_snapshot, (JageWorld* world, uint64_t entity, void** data), "copies an entity's current property block entries into an owned byte buffer (free with memory_free); 0 when none") \
    X(int32_t, texture_blit, (uint64_t source, uint64_t dest), "bilinearly copies a runtime or render texture into a render texture; 0 when unknown or refused") \
    X(uint64_t, texture_encode_jpg_snapshot, (uint64_t texture, int32_t quality, void** data), "one complete baseline JPEG (quality 1 to 100), returns bytes; owned data, free with memory_free") \
    X(uint64_t, screen_capture_request, (void), "requests the host's next presented frame (with screen panels) as an sRGB RGBA8 runtime texture; 0 with a diagnostic when no host presents frames") \
    X(int32_t, screen_capture_poll, (uint64_t request, uint64_t* texture), "0 pending, 1 ready with *texture set to the new runtime texture id, -1 failed or unknown") \
    X(int32_t, material_get_queue, (uint64_t material), "a material's render queue; 2000 when unknown")                    \
    X(int32_t, render_texture_resize, (uint64_t texture, uint32_t width, uint32_t height), "resizes a render texture in place, rebinding materials that sample it; 0 when unknown or zero-sized") \
    X(int32_t, render_texture_release, (uint64_t texture), "frees the GPU texture backing a render texture while keeping its id and size; a later use or resize recreates it") \
    X(int32_t, material_is_skybox, (uint64_t material), "1 when material is 0 or names a skybox shader; 0 with a warning naming the material and shader when refused for Environment.skybox")

/* The frame end's compose for a driver that runs the managed frame end itself (the C# test runner, manual 11, "Transforms"), appended after the render overrides. */
#define JAGE_ABI_FRAME_COMPOSED(X) \
    X(void, sim_frame_composed, (JageSim* sim), "after the managed frame end: the world's LocalToWorld composed from every Transform written up to now, as a host's frame end does")

/* The player's text of a version refusal (manual 27, "Protocol version"), appended after the field wrapper row. */
#define JAGE_ABI_NET_VERSION(X) \
    X(uint32_t, net_version_refusal_text, (JageWorld* world, char* out, uint32_t capacity), "player text after a ticket protocol mismatch or VersionMismatch close, including known differences; returns its byte count, 0 without a refusal")

/* The built game's identity from its signed manifest (manual 28, "The game's identity"); every text empty in the editor and an unbuilt run. */
#define JAGE_ABI_GAME_IDENTITY(X) \
    X(uint32_t, app_build_id_snapshot, (char** text), "one owned snapshot of this build's id, the hash of its signed manifest (64 hex digits); exact byte length, free text with memory_free") \
    X(uint32_t, app_content_id_snapshot, (char** text), "one owned snapshot of this build's content id, the hash of its content files' list (64 hex digits); exact byte length, free text with memory_free") \
    X(uint32_t, app_code_id_snapshot, (char** text), "one owned snapshot of the game's code id, the manifest's player.code (64 hex digits; empty when the build's code is untrusted), the same for every role and platform built from one tree; exact byte length, free text with memory_free")

/* A client's correction table and log (manual 27, "Correction attribution"), appended after the game identity rows. */
#define JAGE_ABI_NET_CORRECTIONS(X) \
    X(uint32_t, net_corrections_snapshot, (JageWorld* world, char** text), "a client's correction table, a line per row, most first: ghost type, component, field, first, near the step, largest difference, step, tab separated; free text with memory_free") \
    X(int32_t, net_corrections_reset, (JageWorld* world), "clears a client's correction table; 0 for no client") \
    X(int32_t, net_set_correction_log, (JageWorld* world, int32_t on), "a client's correction log on (1) or off (0); 0 for no client")

/* Player presented world selection (manual chapter 26, "Presented world"), appended after the table's end. */
#define JAGE_ABI_PLAYER_PRESENT(X) \
    X(void, player_present_world, (JageWorld* world), "sets the world the player presents each frame; null clears the override back to the default rule (first joined client world with an active camera, else the host world)") \
    X(JageWorld*, player_presented_world, (void), "the world the player currently presents (override if set, else first joined client world with an active camera, else the host world); null when no player host is active")

/* Diagnostic names for script-created render objects (manual 22, "Rendering"), appended after the player present-world rows. */
#define JAGE_ABI_RENDER_NAMES(X) \
    X(void, render_set_object_name, (uint64_t id, const char* name, uint32_t length), "sets the current diagnostic name of a script-created mesh, texture, render texture or material")

/* Asynchronous presented-frame RGBA8 byte readback (manual 22 & 26), appended after render_set_object_name. */
#define JAGE_ABI_SCREEN_CAPTURE_BYTES(X) \
    X(int32_t, screen_capture_poll_bytes_snapshot, (uint64_t request, uint32_t* width, uint32_t* height, void** data, uint64_t* byte_count), "polls a screen_capture_request for RGBA8 top-down bytes without creating a GPU texture: 0 while the GPU copy is in flight, 1 with owned bytes (free with memory_free), -1 on failure")

/* Presentation-only entity visual readiness (manual 15 & 22), appended after screen_capture_poll_bytes_snapshot. */
#define JAGE_ABI_VISUAL_READY(X) \
    X(int32_t, entity_visual_ready, (JageWorld* world, uint64_t entity), "1 when the entity's visual assets are bound; presentation only")

/* Assets.Bind (manual 22, "Assets bound ahead"), appended after entity_visual_ready: the state and the bound answer are presentation only. */
#define JAGE_ABI_ASSETS_BIND(X) \
    X(uint64_t, assets_bind, (const uint64_t* ids, uint32_t count), "binds mesh and material assets ahead of their first use, pinned until assets_bind_release; the group, done at once where nothing binds off the frame") \
    X(uint32_t, assets_bind_state, (uint64_t group, uint32_t* failed), "the group's ids still binding, and into failed (may be null) those whose read failed; presentation only") \
    X(void, assets_bind_release, (uint64_t group), "ends the group: its pins go, its assets stay bound until a release finds them unused") \
    X(int32_t, asset_bound, (uint64_t id), "1 when the asset is bound as a mesh or a material; presentation only")

/* Player run protocols (manual chapter 26). */
#define JAGE_ABI_PLAYER(X) \
    X(int32_t, player_protocol_start, (const char* path, uint32_t length, double interval_seconds), "starts a player run protocol at a new file path; interval 0.001 to 3600 seconds, 0 when refused") \
    X(int32_t, player_protocol_stop, (void), "flushes the remaining interval and summary and closes the player run protocol; 0 on failure") \
    X(int32_t, player_protocol_mark, (const char* name, uint32_t length, const char* value, uint32_t value_length), "adds a named value at the player frame clock to the run protocol; 0 without an active protocol")

/* Photos and recordings of the player's frame (manual chapter 26, "Photos and recordings"): a relative name lands in the shared data path
   (Android: the app's external files folder), results are JAGE_CAPTURE_*; the host carries a request out at its next frame. */
#define JAGE_ABI_CAPTURE(X)                                                                                                 \
    X(int32_t, capture_photo, (const char* name, uint32_t length, uint32_t flags), "a PNG of the next frame at the swapchain's size (flags 1: with the screen panels), written off the frame thread; JAGE_CAPTURE_PHOTO_WRITTEN or _FAILED follows") \
    X(int32_t, capture_record, (const char* name, uint32_t length, const uint32_t* params, uint32_t flags), "starts an MP4 of the frames: params[4] width, height, fps, bitrate (0: from size and rate), flags 1 the mixer's output as AAC, 2 with the screen panels; JAGE_CAPTURE_NO_ENCODER where the platform has none") \
    X(int32_t, capture_stop, (void), "ends the recording: end of stream, the file finished; JAGE_CAPTURE_RECORDING_FINISHED follows") \
    X(uint32_t, capture_state, (uint32_t* out), "0 idle, 1 recording, 2 paused, 3 starting; out[6] width, height, fps the encoder took, frames sent, slots missed, paused milliseconds") \
    X(uint32_t, capture_event, (uint32_t* kind, char* out, uint32_t capacity), "the oldest event's kind (JAGE_CAPTURE_PHOTO_WRITTEN ...) and its path, a failure's reason after a newline, into out when it fits, and then it is taken; the length it needs, 0 when none")

/* Voxel meshing (manual chapters 10 and 22): the importer's mesher on a grid built in code; voxels are x, y, z, colour index bytes (inside size, index 1 to 255), palette 256 entries 0xAABBGGRR,
   glow 256 flags, options = voxel size, occlusion strength, bounds padding; flags 1 occlusion, 2 greedy; lod 0 to 2. Any value out of range, or a mesh that is no runtime mesh, answers 0. */
#define JAGE_ABI_VOXEL(X)                                                                                                   \
    X(int32_t, voxel_mesh, (uint64_t mesh, const uint32_t* size, const uint8_t* voxels, uint32_t count, const uint32_t* palette, const uint8_t* glow, const float* options, uint32_t flags, uint32_t lod, uint8_t* glowing), "fills a runtime mesh with the mesh of a voxel grid: submesh 0 the surface, then one submesh per glowing colour (their indices into glowing); the submesh count, 0 when refused; glowing (null skips it) must hold 255 bytes, one per glowing colour is written")

/* Content identities: the first 16 SHA-256 bytes as two big-endian uint64_t halves, high then low. */
#define JAGE_ABI_CONTENT_HASH(X) \
    X(int32_t, content_hash_compute, (const uint8_t* data, uint32_t length, uint64_t* out), "hashes bytes into out[2], high then low; 0 for null output or null data with nonzero length") \
    X(void*, content_hash_create, (void), "creates an empty SHA-256 stream; null on allocation failure; release with content_hash_destroy") \
    X(int32_t, content_hash_append, (void* stream, const uint8_t* data, uint32_t length), "appends bytes; 0 for null stream or null data with nonzero length") \
    X(int32_t, content_hash_finish, (const void* stream, uint64_t* out), "copies the stream's current content hash into out[2] without consuming it; 0 for null stream or output") \
    X(int32_t, content_hash_reset, (void* stream), "resets a stream to empty; 0 for null") \
    X(void, content_hash_destroy, (void* stream), "destroys a stream; null is accepted")

/* Enableable components, shared values and query operations (manual 06, "Enableable components", "Shared components", "Queries"). */
#define JAGE_ABI_ECS_FILTERS(X)                                                                                             \
    X(void, entity_set_component_enabled, (JageWorld* world, uint64_t entity, uint64_t type, int32_t enabled), "an enableable component's bit, no structural change; main thread") \
    X(int32_t, entity_component_enabled, (JageWorld* world, uint64_t entity, uint64_t type), "1 when the entity has the component and its bit is on (a component without a bit is on)") \
    X(int32_t, chunk_component_enabled, (JageChunk* chunk, uint32_t row, uint64_t type), "1 when the row has the component and its bit is on") \
    X(int32_t, chunk_set_component_enabled, (JageChunk* chunk, uint32_t row, uint64_t type, int32_t enabled), "flips a row's bit in the chunk call (the system declares the type a write); 0 when the column has no bit") \
    X(uint64_t, chunk_row_word, (JageChunk* chunk, uint32_t word), "rows 64 * word to 64 * word + 63 that are the query's rows, as bits (the entity bit unless the query includes disabled entities, and the component conditions)") \
    X(uint64_t, chunk_shared_value, (JageChunk* chunk, uint64_t type), "the chunk's shared value of a type, 0 without one") \
    X(void, cmd_set_component_enabled, (JageCommands* commands, uint64_t entity, uint64_t type, int32_t enabled), "records a component bit change") \
    X(void, cmd_set_shared, (JageCommands* commands, uint64_t entity, uint64_t type, uint64_t value), "records a shared value change (a structural change at playback)") \
    X(void, cmd_remove_shared, (JageCommands* commands, uint64_t entity, uint64_t type), "records the removal of a shared value") \
    X(void, entity_set_shared, (JageWorld* world, uint64_t entity, uint64_t type, uint64_t value), "moves the entity to the archetype with that shared value; main thread") \
    X(void, entity_remove_shared, (JageWorld* world, uint64_t entity, uint64_t type), "moves the entity to the archetype without a shared value of the type") \
    X(int32_t, entity_shared_value, (JageWorld* world, uint64_t entity, uint64_t type, uint64_t* value), "1 and the value when the entity carries a shared value of the type") \
    X(JageQuery*, query_create_filtered, (JageWorld* world, const JageQueryDesc* desc, const JageQueryFilter* filter), "a cached query with enable bit and shared value conditions; query_destroy frees it") \
    X(void, query_set_shared_filter, (JageQuery* query, const uint64_t* types, const uint64_t* values, uint32_t count), "replaces shared filters for the named types and rematches archetypes. Zero entries clear all exact filters") \
    X(int32_t, query_any, (JageQuery* query), "1 when the query holds a row") \
    X(void, query_set_enabled, (JageQuery* query, int32_t enabled), "the entity bit of every row the query holds; main thread") \
    X(uint64_t, query_set_component_enabled, (JageQuery* query, uint64_t type, int32_t enabled), "a component's bit on every row the query holds; the rows; main thread") \
    X(uint64_t, query_destroy_entities, (JageQuery* query), "destroys every row the query holds; the count; main thread") \
    X(int32_t, chunk_entity_enabled, (JageChunk* chunk, uint32_t row), "1 when the row's entity is enabled, whatever its component bits") \
    X(uint32_t, sim_add_system_filtered, (JageSim* sim, const JageSystemDesc* desc, const JageQueryFilter* filter), "schedules a system whose query has enable bit and shared value conditions; 0xFFFFFFFF when refused")

/* Owned UTF-8 snapshots: one capture per call, released through memory_free. */
#define JAGE_ABI_TEXT_SNAPSHOTS(X) \
    X(uint32_t, app_arguments_snapshot, (char** text), "one owned snapshot of app_arguments; exact byte length, free text with memory_free") \
    X(uint32_t, app_loading_status_snapshot, (char** text), "one owned snapshot of app_loading_status; exact byte length, free text with memory_free") \
    X(uint32_t, app_text_snapshot, (uint32_t which, char** text), "one owned snapshot of app_text; exact byte length, free text with memory_free") \
    X(uint32_t, asset_path_snapshot, (uint64_t asset, char** text), "one owned snapshot of asset_path; exact byte length, free text with memory_free") \
    X(uint32_t, audio_parameters_snapshot, (char** text), "one owned snapshot of audio_parameters; exact byte length, free text with memory_free") \
    X(uint32_t, audio_stats_snapshot, (char** text), "one owned snapshot of audio_stats; exact byte length, free text with memory_free") \
    X(uint32_t, csg_events_snapshot, (JageWorld* world, char** text), "one owned snapshot of csg_events; exact byte length, free text with memory_free") \
    X(uint32_t, csg_state_snapshot, (JageWorld* world, uint64_t body, char** text), "one owned snapshot of csg_state; exact byte length, free text with memory_free") \
    X(uint32_t, entity_name_snapshot, (JageWorld* world, uint64_t entity, char** text), "one owned snapshot of entity_name; exact byte length, free text with memory_free") \
    X(uint32_t, input_text_snapshot, (char** text), "one owned snapshot of input_text; exact byte length, free text with memory_free") \
    X(int64_t, kv_get_snapshot, (uint64_t store, const char* key, uint32_t key_length, char** text), "one owned snapshot of kv_get; exact byte length, free text with memory_free") \
    X(uint32_t, kv_keys_snapshot, (uint64_t store, const char* prefix, uint32_t length, char** text), "one owned snapshot of kv_keys; exact byte length, free text with memory_free") \
    X(uint32_t, loc_language_snapshot, (char** text), "one owned snapshot of loc_language; exact byte length, free text with memory_free") \
    X(uint32_t, loc_languages_snapshot, (char** text), "one owned snapshot of loc_languages; exact byte length, free text with memory_free") \
    X(uint32_t, loc_localize_snapshot, (const char* key, uint32_t length, char** text), "one owned snapshot of loc_localize; exact byte length, free text with memory_free") \
    X(uint32_t, loc_sources_snapshot, (char** text), "one owned snapshot of loc_sources; exact byte length, free text with memory_free") \
    X(uint32_t, net_stats_snapshot, (JageWorld* world, char** text), "one owned snapshot of net_stats; exact byte length, free text with memory_free") \
    X(uint32_t, physics_events_snapshot, (JageWorld* world, char** text), "one owned snapshot of physics_events; exact byte length, free text with memory_free") \
    X(uint32_t, prefab_name_snapshot, (uint64_t handle, char** text), "one owned snapshot of prefab_name; exact byte length, free text with memory_free") \
    X(uint32_t, prefs_get_snapshot, (const char* key, uint32_t key_length, char** text), "one owned snapshot of prefs_get; exact byte length, free text with memory_free") \
    X(uint32_t, profile_names_snapshot, (char** text), "one owned snapshot of profile_names; exact byte length, free text with memory_free") \
    X(uint32_t, save_capture_snapshot, (JageWorld* world, uint64_t entity, char** text), "one owned snapshot of save_capture; exact byte length, free text with memory_free") \
    X(uint32_t, save_request_snapshot, (const char* request, uint32_t length, char** text), "one owned snapshot of save_request; exact byte length, free text with memory_free") \
    X(uint32_t, scene_issues_snapshot, (JageWorld* world, uint32_t scene, char** text), "one owned snapshot of scene_issues; exact byte length, free text with memory_free") \
    X(uint32_t, scene_name_snapshot, (JageWorld* world, uint32_t scene, char** text), "one owned snapshot of scene_name; exact byte length, free text with memory_free") \
    X(uint32_t, ui_document_data_snapshot, (uint64_t document, char** text), "one owned snapshot of ui_document_data; exact byte length, free text with memory_free") \
    X(uint32_t, ui_document_issues_snapshot, (uint64_t document, char** text), "one owned snapshot of ui_document_issues; exact byte length, free text with memory_free") \
    X(uint32_t, ui_element_attribute_snapshot, (uint64_t element, const char* key, uint32_t key_length, char** text), "one owned snapshot of ui_element_attribute; exact byte length, free text with memory_free; JAGE_UI_RELEASED_ELEMENT when the element was released") \
    X(uint32_t, ui_element_background_snapshot, (uint64_t element, char** text), "one owned snapshot of ui_element_background; exact byte length, free text with memory_free") \
    X(uint32_t, ui_element_classes_snapshot, (uint64_t element, char** text), "one owned snapshot of ui_element_classes; exact byte length, free text with memory_free") \
    X(uint32_t, ui_element_inline_style_snapshot, (uint64_t element, const char* property, uint32_t property_length, char** text), "one owned snapshot of ui_element_inline_style; exact byte length, free text with memory_free; JAGE_UI_RELEASED_ELEMENT when the element was released") \
    X(uint32_t, ui_element_name_snapshot, (uint64_t element, char** text), "one owned snapshot of ui_element_name; exact byte length, free text with memory_free") \
    X(uint32_t, ui_element_text_snapshot, (uint64_t element, char** text), "one owned snapshot of ui_element_text; exact byte length, free text with memory_free") \
    X(uint32_t, ui_element_type_snapshot, (uint64_t element, char** text), "one owned snapshot of ui_element_type; exact byte length, free text with memory_free") \
    X(uint32_t, app_resolutions_snapshot, (void** data), "one resolution list, three uint32 values per result; owned data, free with memory_free") \
    X(uint64_t, asset_read_snapshot, (uint64_t asset, void** data), "one asset byte array, returns bytes; owned data, free with memory_free") \
    X(uint32_t, scene_list_snapshot, (JageWorld* world, void** data), "one scene id array, returns count; owned data, free with memory_free") \
    X(uint32_t, ui_element_query_snapshot, (uint64_t element, const char* selector, uint32_t length, void** data), "one selector result array, returns count; owned data, free with memory_free") \
    X(uint32_t, mesh_get_snapshot, (uint64_t mesh, uint32_t attribute, uint32_t submesh, void** data), "one mesh attribute array, returns element count; owned data, free with memory_free") \
    X(uint32_t, mesh_lods_snapshot, (uint64_t mesh, uint32_t submesh, void** data), "one LOD array, two uint32 values per result; owned data, free with memory_free") \
    X(uint64_t, texture_encode_png_snapshot, (uint64_t texture, void** data), "one complete PNG, returns bytes; owned data, free with memory_free") \
    X(uint32_t, anim_layer_name_snapshot, (JageWorld* world, uint64_t entity, int32_t layer, char** text), "one owned layer name; exact bytes, free text with memory_free") \
    X(uint32_t, anim_parameter_info_snapshot, (JageWorld* world, uint64_t entity, int32_t index, uint32_t* type, char** text), "one owned parameter name and its type; exact bytes, free text with memory_free") \
    X(uint32_t, physics_overlap_snapshot, (JageWorld* world, uint32_t shape, const float* size, const float* rotation, const float* center, uint32_t layers, uint32_t flags, uint64_t ignore, void** data), "one collider entity array in id order, returns count; owned data, free with memory_free")

#define JAGE_ABI_UI_INTERACTION(X) \
    X(int32_t, ui_element_capture_pointer, (uint64_t element, uint32_t pointer, int32_t capture), "captures or releases a pointer id; 0 for a detached element or a full capture table") \
    X(int32_t, ui_element_has_pointer_capture, (uint64_t element, uint32_t pointer), "1 when this element holds the pointer id") \
    X(void, ui_document_pointer_id, (uint64_t document, const JageUiEvent* event, uint32_t pointer), "pointer input with its id; cancellation releases that id") \
    X(void, ui_element_blur, (uint64_t element), "releases focus only when this element holds it") \
    X(int32_t, ui_element_convert_point, (uint64_t from, uint64_t to, float x, float y, float* out), "converts to out[2]; a zero endpoint is panel space, 0 for a singular transform or different trees") \
    X(void, ui_element_listen_trickle, (uint64_t element, uint32_t mask), "capture callbacks for pointer and key event bits; JAGE_UI_TRICKLE_DOWN in modifiers") \
    X(void, ui_document_key_event, (uint64_t document, uint32_t key, uint32_t modifiers, int32_t down, int32_t repeat), "key down or up with the platform key identity on the focused element") \
    X(int32_t, ui_element_list_configure, (uint64_t element, uint32_t count, float row_height), "sets a virtual list item count and fixed row height; 0 for invalid values") \
    X(void, ui_element_list_info, (uint64_t element, uint32_t* out, float* row_height), "out[2] item count and selected index, and the fixed row height") \
    X(void, ui_element_list_refresh, (uint64_t element), "rebinds the visible rows on the next update") \
    X(void, ui_element_list_select, (uint64_t element, uint32_t index, int32_t notify), "selects an item and scrolls it into view") \
    X(void, ui_element_list_scroll, (uint64_t element, uint32_t index), "scrolls an item into view without changing selection") \
    X(uint64_t, ui_element_list_row, (uint64_t element, uint32_t index), "the visible row bound to the item index, 0 off screen") \
    X(int32_t, ui_document_sorting_order, (uint64_t document, int32_t order, int32_t write), "gets the sorting order, or sets it with write 1; larger orders draw above smaller ones") \
    X(void, ui_paint_text, (void* list, uint64_t element, const char* text, uint32_t length, float x, float y, float max_width, const JageRgba* color), "draws text from an element paint callback in its local coordinates and computed text style") \
    X(uint32_t, ui_element_caret, (uint64_t element, uint32_t index, int32_t write), "gets or sets a text field caret in Unicode code points")

/* Graphics settings (manual chapters 15, 22 and 26). */
#define JAGE_ABI_QUALITY(X) \
    X(uint32_t, quality_get, (const char* key, uint32_t length, char* out, uint32_t capacity), "the resolved state as UTF-8; UINT32_MAX for an unknown key or no settings host") \
    X(int32_t, quality_set, (const char* key, uint32_t length, const char* state, uint32_t state_length, uint32_t player_choice), "sets a quality key: player_choice 0 game, 1 saved player choice, 2 remove game override with null state and zero length, 0 when refused") \
    X(uint32_t, quality_count, (void), "the feature count in sorted key order") \
    X(uint32_t, quality_feature, (uint32_t index, uint32_t field, char* out, uint32_t capacity), "UTF-8 feature field: 0 key, 1 state, 2 source, 3 reason, 4 apply class, 5 cost class, 6 active state, 7 restart required (true or false), 8 group, 9 label, 10 description, 11 states; UINT32_MAX if absent") \
    X(int32_t, quality_lock, (const char* key, uint32_t length, int32_t locked), "locks or unlocks a key against the player's file; command line and capabilities still win") \
    X(int32_t, quality_save, (void), "writes graphics.json, excluding command-line overrides; 0 on failure") \
    X(uint64_t, quality_generation, (void), "changes at a frame boundary when the resolved settings change")

/* A fault of game code as one event (manual 22, "Faults"): its line for the run's faults and its full text, which the engine emits as
   an Error itself; appended at the table's end, script_fault keeps its row. */
#define JAGE_ABI_FAULT_APPENDED(X) \
    X(void, script_fault_emit, (JageSim* sim, uint32_t system, const char* subsystem, const char* line, uint32_t line_length, const char* detail, uint32_t detail_length), "game code threw into the engine, the row new code calls: records line as script_fault does and emits detail (the exception with its stack) as an Error of subsystem; system UINT32_MAX when none")

#define JAGE_ABI_NET_APPENDED(X) \
    X(uint32_t, net_lag_rig, (JageWorld* world, const float* segments, const uint32_t* zones, uint32_t count), "server: a rig of capsules for NetHitRig, 7 floats each (a, b, radius in the root's space) and a zone each; its id, 0 when none") \
    X(int32_t, net_lag_raycast, (JageWorld* world, uint32_t tick, float fraction, const float* origin, const float* direction, float max_distance, uint64_t ignore, uint64_t* hit, float* hit_data, uint32_t* zone), "server: lag compensation at a tick and the fraction from the tick before: the nearest capsule or sphere a ray hits; hit_data the distance and the point") \
    X(uint32_t, net_lag_gather, (JageWorld* world, uint32_t tick, float fraction, const float* center, float reach, uint64_t ignore, void* candidates, uint32_t capacity, uint32_t* used_tick), "server: the ghosts within reach of a point at a tick and fraction, 64 bytes each (entity, position, rotation, scale, rig, sphere radius, sphere center, 4 bytes padding), and the tick the history clamped to; the count found") \
    X(int32_t, net_switch_server, (JageWorld* world, const uint8_t* token, uint32_t length), "a client switches its connection in place to the server of a connect token (a zone handover): every ghost goes but its own, which stay as NetStandIn until the new server's; 0 when refused") \
    X(uint32_t, net_connection_events, (JageWorld* world, void* out, uint32_t capacity), "the link state changes the last receive listed (with those a connect or switch made since the receive before), 16 bytes each (connection entity, connection id, state, reason, the close's game code as uint16); the count, written up to capacity") \
    X(int32_t, net_connection_stats, (JageWorld* world, uint64_t connection, void* out, uint32_t size), "a connection's numbers into 80 bytes (id, newest input tick, newest snapshot tick, padding, snapshots, rtt ms, packets sent, received, lost, bytes sent, received, loss); a client takes its own connection; 0 when none") \
    X(uint32_t, net_ghost_types, (JageWorld* world, void* out, uint32_t capacity), "the ghost types of a world, 40 bytes each (type hash, prefab entity, ghosts, bytes, image bytes, buffers); the count, written up to capacity") \
    X(uint32_t, net_ghost_type_name, (JageWorld* world, uint32_t index, char* out, uint32_t capacity), "the name of the ghost type at an index of net_ghost_types; the length the text needs") \
    X(uint32_t, net_statistics, (JageWorld* world, uint64_t* out, uint32_t count), "replication counters, up to 12 (snapshots, snapshot bytes, ghosts, connections, in game, commands, events sent, received, inputs invalid, refused, corrections, newest tick); the count written") \
    X(int32_t, net_input_clear_found, (JageWorld* world, uint64_t entity, uint64_t type), "net_input_clear that answers: forgets an entity's input history of a type, what came before reads as no input; 0 when it has none") \
    X(int32_t, net_close, (JageWorld* world, uint32_t reason), "a client closes its connection; the server learns the reason (NetDisconnectReason); 0 for a world that is no client") \
    X(int32_t, net_simulated_pose, (JageWorld* world, uint64_t entity, float* out), "a client's presented predicted ghost as the simulation has it, without the correction offset the frame draws: position xyz, rotation xyzw (7 floats); 0 when the frame did not present it") \
    X(int32_t, net_correction_offset, (JageWorld* world, uint64_t entity, float* out), "the fading correction offset of a predicted ghost: position xyz, rotation xyzw (7 floats); 0 when it has none")

/* Renderer rows appended after the table's end, so every older row keeps its offset. */
#define JAGE_ABI_RENDER_APPENDED(X) \
    X(uint32_t, render_stats, (char* out, uint32_t capacity), "the renderer's last frame as JSON: instance store records, bytes and their peak, entered, left, waiting, frozen culling; the length the text needs")

/* Java calls (manual 04, "Java calls"); off Android every call answers JAGE_JAVA_NOT_AVAILABLE. JageJavaValue is platform::java::Value:
   type with ARRAY, NULL, UTF16; count; bits (a scalar or a handle); data (text, elements, handles or string values). Names UTF-16. */
#define JAGE_JAVA_VOID 0u
#define JAGE_JAVA_BOOLEAN 1u
#define JAGE_JAVA_BYTE 2u
#define JAGE_JAVA_CHAR 3u
#define JAGE_JAVA_SHORT 4u
#define JAGE_JAVA_INT 5u
#define JAGE_JAVA_LONG 6u
#define JAGE_JAVA_FLOAT 7u
#define JAGE_JAVA_DOUBLE 8u
#define JAGE_JAVA_STRING 9u
#define JAGE_JAVA_OBJECT 10u
#define JAGE_JAVA_ARRAY 0x10u
#define JAGE_JAVA_NULL 0x20u
#define JAGE_JAVA_UTF16 0x40u
#define JAGE_JAVA_OK 0
#define JAGE_JAVA_NOT_AVAILABLE 1
#define JAGE_JAVA_NO_CLASS 2
#define JAGE_JAVA_NO_MEMBER 3
#define JAGE_JAVA_AMBIGUOUS 4
#define JAGE_JAVA_EXCEPTION 5
#define JAGE_JAVA_BAD_ARGUMENT 6
#define JAGE_JAVA_RELEASED 7
#define JAGE_JAVA_FULL 8
#define JAGE_JAVA_METHOD 0u
#define JAGE_JAVA_STATIC_METHOD 1u
#define JAGE_JAVA_CONSTRUCTOR 2u
#define JAGE_JAVA_FIELD 3u
#define JAGE_JAVA_STATIC_FIELD 4u
#define JAGE_JAVA_FRAME 0u
#define JAGE_JAVA_IMMEDIATE 1u
#define JAGE_ABI_JAVA_CONSTANTS(X) X(JAGE_JAVA_VOID) X(JAGE_JAVA_BOOLEAN) X(JAGE_JAVA_BYTE) X(JAGE_JAVA_CHAR) X(JAGE_JAVA_SHORT) X(JAGE_JAVA_INT) X(JAGE_JAVA_LONG) \
    X(JAGE_JAVA_FLOAT) X(JAGE_JAVA_DOUBLE) X(JAGE_JAVA_STRING) X(JAGE_JAVA_OBJECT) X(JAGE_JAVA_ARRAY) X(JAGE_JAVA_NULL) X(JAGE_JAVA_UTF16) X(JAGE_JAVA_METHOD) \
    X(JAGE_JAVA_STATIC_METHOD) X(JAGE_JAVA_CONSTRUCTOR) X(JAGE_JAVA_FIELD) X(JAGE_JAVA_STATIC_FIELD) X(JAGE_JAVA_FRAME) X(JAGE_JAVA_IMMEDIATE)
#define JAGE_ABI_JAVA(X) \
    X(int32_t, java_available, (void), "1 on Android with an activity") \
    X(int32_t, java_class, (const uint16_t* name, uint32_t length, uint64_t* out), "status; a class handle through the app's class loader") \
    X(int32_t, java_activity, (uint64_t* out), "status; a new handle of the current activity") \
    X(int32_t, java_member, (uint64_t cls, uint32_t kind, const uint16_t* name, uint32_t name_length, const char* descriptor, uint32_t descriptor_length, uint64_t* out), "status; the member with this JNI descriptor") \
    X(int32_t, java_call, (uint64_t member, uint64_t target, const JageJavaValue* args, uint32_t count, JageJavaValue* result), "status; result text and elements stay valid until the thread's next java call; a null result discards it (no handle, no copy)") \
    X(int32_t, java_call_named, (uint64_t target, uint32_t kind, const uint16_t* name, uint32_t name_length, const JageJavaValue* args, uint32_t count, uint32_t result_type, JageJavaValue* result), "status; resolves by the arguments (cached), then calls or reads or writes the field; a null result discards it") \
    X(int32_t, java_field, (uint64_t member, uint64_t target, const JageJavaValue* set, JageJavaValue* get), "status; writes when set is given, else reads") \
    X(int32_t, java_retain, (uint64_t handle, uint64_t* out), "status; a second handle of the object") \
    X(void, java_release, (uint64_t handle), "releases a handle; any thread") \
    X(uint32_t, java_error, (uint32_t which, const uint16_t** text), "the thread's last failure: 0 its status (text null), 1 the message, 2 the exception class; the length in UTF-16 units") \
    X(uint32_t, java_stats, (uint64_t* out, uint32_t capacity), "live, peak, attached threads, members, calls, exceptions, resolutions, scratch bytes, Java ns, callbacks, callback calls, callback drops; the count") \
    X(int32_t, java_class_of, (uint64_t object, uint64_t* out), "status; a class handle of the object's runtime class")

/* The game's suspension (manual 22, "Application"; manual 04, "Suspend and resume"): run-time state of the process, no setting. */
#define JAGE_ABI_LIFECYCLE(X) \
    X(uint8_t, app_suspend_state, (JageSuspendState* out), "fills *out with one consistent copy of the suspension state up to out->size; 1, or 0 when out is null or its size is under 4") \
    X(uint32_t, app_suspend_watch, (uint32_t bits), "the managed side tells which handlers exist: bit 0 Suspending, bit 1 Resumed; the bits before")

#define JAGE_ABI_UI_APPENDED(X) \
    X(uint32_t, ui_element_flex_direction, (uint64_t element), "the computed flex direction (0 Column, 1 ColumnReverse, 2 Row, 3 RowReverse)") \
    X(uint32_t, ui_element_selection, (uint64_t element, uint32_t* caret, uint32_t* anchor, int32_t write), "gets or sets a text field selection (caret and anchor in Unicode code points)")

#define JAGE_ABI_APP_PATHS(X) \
    X(uint32_t, app_loose_data_path_snapshot, (char** text), "one owned snapshot of the loose data root; exact byte length, free text with memory_free")
#define JAGE_ABI_NATIVE_LIBRARY(X) \
    X(void*, native_library_listed, (const char* name, uint32_t length), "the loaded image of a native library this build lists, for a P/Invoke's library name in any spelling (with or without lib, with or without the extension): the system's handle, null for a name the build does not list")

/* Localisation from C# (manual 12, "From C#"), appended after the runtime rows. Parameters are records of a kind byte (0 a
   64-bit integer, 1 a double, 2 UTF-8 text, 3 a float widened to a double), the name's byte length as uint32, the name, then 8 value bytes or the text's uint32 length and bytes. */
#define JAGE_ABI_LOCALIZATION_APPENDED(X) \
    X(uint32_t, loc_localize_with_snapshot, (const char* key, uint32_t length, const uint8_t* parameters, uint32_t parameters_length, uint32_t mode, int64_t count, char** text), "a term's text with parameters, mode 0 the parameters' plural count, 1 count as the plural, 2 count as the ordinal; 0xFFFFFFFF when no source defines it, free text with memory_free") \
    X(uint32_t, loc_parameter_names_snapshot, (const char* key, uint32_t length, char** text), "the parameter names a term's texts in the current language reference, one per line; 0xFFFFFFFF when no source defines it, free text with memory_free") \
    X(uint64_t, loc_version, (void), "moves with every language switch and every load of the sources") \
    X(int32_t, loc_plural_marker_priority, (int32_t value), "1 when a {#name} placeholder's number picks the plural before the last integer; value 0 or 1 sets it, -1 reads") \
    X(void, loc_set_device_language, (const char* code, uint32_t length), "the device language the first pick takes; while the player has chosen none the language is picked again") \
    X(uint32_t, loc_steam_language_snapshot, (const char* api, uint32_t length, char** text), "the language code of a Steam API language name, empty when Steam has no such language; free text with memory_free")

/* The host's log and every diagnostic for C# (manual 26, "The player log"), appended after the localisation rows. The listener is void (*)(void* user,
   int32_t severity, const char* subsystem, uint32_t subsystem_length, const char* text, uint32_t length) on the emitting thread, after the host's sink. */
#define JAGE_ABI_LOG_APPENDED(X) \
    X(uint32_t, app_log_path_snapshot, (int32_t previous, char** text), "the host's log file, previous 1 the previous run's kept beside it; empty when there is none, free text with memory_free") \
    X(void, diag_listen, (void* listener, void* user), "every diagnostic from now on to listener on its emitting thread, chained after the host's sink; null stops")

/* Fonts from C# for the interface's text (manual 13, "Fonts from C#"), appended after the log rows. A face is its index in the set plus 1. */
#define JAGE_ABI_UI_FONTS(X) \
    X(uint32_t, ui_font_add, (const char* family, uint32_t family_length, const uint8_t* bytes, uint32_t size), "a TrueType or OpenType font's bytes, copied, as a face after the set's faces; the face, 0 when the bytes are no font") \
    X(int32_t, ui_font_language_order, (const char* language, uint32_t length, const uint32_t* faces, uint32_t count), "the faces a language's text (and its regions') tries after the style's family, before the set's order; count 0 clears it; 0 for an unknown face")

/* A labelled TextField's wrapper (manual 13, the password field), appended after the frame compose row. */
#define JAGE_ABI_UI_FIELD_WRAPPER(X) \
    X(void, ui_element_mark_field_wrapper, (uint64_t element), "marks a labelled TextField's wrapper: its own text is protected while its input is a password field; nothing clears the mark")

/* Simulation-tier tweens for C# (manual 43, "C# surface"), appended after Assets.Bind. */
#define JAGE_ABI_TWEEN(X) \
    X(JageTweenQueue*, tween_queue, (JageWorld* world), "the world's shared native start queue written by C# without a boundary crossing; freed with the world") \
    X(uint32_t, tween_drain, (JageWorld* world), "drains the world's shared start queue into its ECS tracks now; returns records drained") \
    X(int32_t, tween_control, (JageWorld* world, const JageTweenHandle* handle, uint32_t control, double argument), "controls one track after draining the queue (0 Pause, 1 Resume, 2 Rewind, 3 Restart, 4 Complete, 5 Kill, 6 Seek, 7 Rate); 1 when it matched") \
    X(uint32_t, tween_control_all, (JageWorld* world, uint32_t filter, uint64_t value, uint32_t control, double argument), "controls every track matching filter (0 Entity, 1 Tag, 2 Group, 3 All) after draining the queue; returns tracks touched") \
    X(int32_t, tween_state, (JageWorld* world, const JageTweenHandle* handle, int64_t* loops, uint64_t* fraction, int32_t* total_loops, uint32_t* flags, double* elapsed), "state of a handle after draining the queue: 0 gone, 1 running, 2 paused, 3 completed, 4 killed; writes phase, total loops, flags and elapsed seconds when non-null") \
    X(uint32_t, tween_events, (JageWorld* world, JageTweenEvent* out, uint32_t capacity), "copies this step's tween events into out up to capacity; returns total event count") \
    X(float, tween_ease_sample, (uint32_t ease, double t), "evaluates one of the 31 built-in eases at t in [0, 1] through the engine's table or closed form") \
    X(int32_t, tween_set_group_rate, (JageWorld* world, uint32_t group, double rate), "sets a group's time scale (0 freezes it) and updates running tracks; 0 when refused") \
    X(double, tween_group_rate, (JageWorld* world, uint32_t group), "a group's time scale (1 by default)") \
    X(int32_t, tween_set_keep_steps, (JageWorld* world, uint32_t steps), "sets the keep window in base steps for ended tracks; 0 when refused") \
    X(uint32_t, tween_keep_steps, (JageWorld* world), "the keep window in base steps") \
    X(int32_t, tween_is_tweening, (JageWorld* world, uint64_t entity), "1 when the entity has any running or paused tween track after draining the queue") \
    X(void, tween_set_dispatch, (JageTweenDispatchFn dispatch), "the managed runtime's per-step tween event dispatcher; null detaches") \
    X(int32_t, tween_start_commands, (JageCommands* cmd, JageWorld* world, const JageTweenRecord* record, JageTweenHandle* out_handle), "records a tween start into a chunk job's command buffer and writes its handle; 1 on success, 0 when refused") \
    X(int32_t, tween_control_commands, (JageCommands* cmd, const JageTweenHandle* handle, uint32_t control, double argument), "records a handle control into a chunk job's command buffer; 1 on success, 0 when refused") \
    X(int32_t, tween_control_all_commands, (JageCommands* cmd, uint32_t filter, uint64_t value, uint32_t control, double argument), "records a filtered control into a chunk job's command buffer; 1 on success, 0 when refused") \
    X(uint32_t, tween_set_queue_capacity, (JageWorld* world, uint32_t capacity), "drains the queue and resizes its pinned record buffer to at least 16 records; returns the new capacity") \
    X(int32_t, tween_set_world_rate, (JageWorld* world, double rate), "sets the world-wide tween time scale (0 freezes all tracks) and updates running tracks; 0 when refused") \
    X(double, tween_world_rate, (JageWorld* world), "the world-wide tween time scale (1 by default)") \
    X(int32_t, tween_watch, (JageWorld* world, const JageTweenHandle* handle), "attaches a watch to a live track so its subsequent events enter the world's watched event list; 1 when matched")

/* Presentation-tier tweens for C# (manual 43, "Presentation tier"), appended after JAGE_ABI_TWEEN. */
#define JAGE_ABI_TWEEN_STAGE(X) \
    X(JageTweenStageQueue*, tween_stage_queue, (JageWorld* world), "the world's shared native stage start queue and inline name arena; freed with the world") \
    X(uint32_t, tween_stage_drain, (JageWorld* world), "drains the world's stage start queue into its presentation stage now; returns records drained") \
    X(int32_t, tween_stage_control, (JageWorld* world, const JageTweenHandle* handle, uint32_t control, double argument), "controls one stage row after draining the queue; 1 when it matched") \
    X(uint32_t, tween_stage_control_all, (JageWorld* world, uint32_t filter, uint64_t value, uint32_t control, double argument), "controls every stage row matching filter (0 Target, 1 Tag, 2 Group, 3 All) after draining; returns rows touched") \
    X(int32_t, tween_stage_state, (JageWorld* world, const JageTweenHandle* handle, int64_t* loops, uint64_t* fraction), "1 when the stage handle is alive after draining, writing its 64.64 LoopTime phase when non-null") \
    X(uint32_t, tween_stage_point, (JageWorld* world, uint32_t point, int64_t scaled_ns, int64_t unscaled_ns), "steps one presentation point (0 Frame, 1 Late) with scaled and unscaled nanoseconds; returns rows advanced") \
    X(uint64_t, tween_stage_frame_writes, (JageWorld* world), "total counted entity-field frame writes performed by this world's stage (decision D2)") \
    X(void, tween_stage_set_dispatch, (JageTweenDispatchFn events, JageTweenManagedFn managed), "the managed runtime's per-frame stage event and managed-setter batch dispatchers; null detaches") \
    X(uint32_t, tween_stage_frame, (JageWorld* world, uint64_t cycle, int64_t real_ns), "drains the stage queue and steps Point::Frame once for cycle using the Simulation's scale and pause state; returns rows advanced")

/* Appended audio queries (manual 30), appended after JAGE_ABI_TWEEN_STAGE. */
#define JAGE_ABI_AUDIO_APPENDED(X) \
    X(int32_t, audio_bus_get, (uint32_t bus, uint32_t what, float* out), "reads volume, mute, solo or loudness window bypass of a bus (JAGE_AUDIO_BUS_*); 0 when unknown or null")

/* Script migration steps (manual 03, "Migrations"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_MIGRATION(X) \
    X(int32_t, migration_register, (const char* type, uint32_t from, JageMigrationFn fn, void* user), "registers a migration step from version from to from+1 for type under the entering unit's owner key; 1 when accepted, 0 when refused")

/* Interactive input rebinding (manual 22, "Rebinding"), appended at the end of JageApi. */
#define JAGE_ABI_INPUT_REBIND(X) \
    X(uint32_t, input_frame_presses, (JageInputPress* out, uint32_t capacity), "the controls that went down in this input frame in the host's window: keys and mouse buttons in event order, then pad buttons by slot and button; the count, at most capacity") \
    X(void, input_set_gate, (uint32_t reasons), "what holds input back from the screen panels: JAGE_INPUT_GATE_* bits; 0 lets it pass")

/* Input device classes and active class (manual 04, "Device classes"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_INPUT_DEVICES(X) \
    X(void, input_gamepad_info, (uint32_t index, JageGamepadInfo* out), "a gamepad slot's device class, ids, the system's product text and rumble, whether SetRumble reaches a motor") \
    X(uint64_t, input_device_state, (uint32_t query), "JAGE_DEVICE_ACTIVE_CLASS, _DETECTED_CLASS, _PINNED_CLASS, _ACTIVE_GAMEPAD (0xFFFFFFFF none), _EPOCH, _POST_LOAD_CLASS, _KEY_LABEL_EPOCH") \
    X(void, input_pin_class, (uint32_t device_class), "pins the active device class; 0 follows the devices") \
    X(uint32_t, input_add_gamepad_class, (uint32_t device_class), "a virtual gamepad of a class; its slot, 0xFFFFFFFF when every slot is taken")

/* Input prompt glyphs and sets (manual 13, "Input glyphs"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_INPUT_GLYPHS(X) \
    X(uint32_t, input_glyph_text, (uint32_t device_class, uint32_t glyph, char* out, uint32_t capacity), "what a player reads on a control for a class; the length") \
    X(uint32_t, input_glyph_native_key, (uint32_t code), "the glyph id of a native key code, 0 when none is free") \
    X(uint64_t, input_glyph_set_builtin, (const char* name, uint32_t length), "a handle on a built-in glyph set, 0 when unknown") \
    X(void, input_glyph_set_use, (uint32_t device_class, uint32_t variant, uint64_t set), "the set a class draws with; 0 is the default") \
    X(void, ui_paint_glyph, (void* draw_list, uint64_t element, uint32_t device_class, uint32_t glyph, float x, float y, float height, const JageRgba* ink), "draws a glyph in a PAINT event with the element's fonts")

/* The mark of a received typed event a Join or switch read with an unread close (manual 29, "Joining again"), appended at the end of JageApi. */
#define JAGE_ABI_NET_EARLIER(X) \
    X(int32_t, net_received_earlier, (JageWorld* world, uint32_t index), "1 when the index-th received typed event came with a close a Join or switch read, so the server before it sent it; 0 otherwise")

/* The strict stop count of a particle system (manual 31, "Stop actions"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_PARTICLE_STOP(X) \
    X(int32_t, particles_stop, (JageWorld* world, uint64_t entity, int64_t* out), "the stop count into out[3]: finished (1 when fired or never started, 0 running, paused or without a count), ticks remaining in 1/65536 base steps (-1 without a running count), the base rate it counts at; 0 without a ParticleEmitter")

/* Runtime audio loading from a file path (manual 30, "Audio files at run time"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_FILE(X) \
    X(uint64_t, audio_clip_load_file, (const char* path, uint32_t length, char** error_out, uint32_t* error_length), "an Ogg Vorbis or WAV clip from a contained path, streaming long files. A live frame can get a pending handle. Immediate refusal returns 0 with owned UTF-8 error text freed with memory_free")

/* Draw into a runtime or render texture on the render graph (manual 15, "Drawing into textures"), appended at the end of JageApi. */
#define JAGE_ABI_TEXTURE_DRAW(X) \
    X(int32_t, texture_draw, (uint64_t target, const JageTextureDrawOp* ops, uint32_t count), "draws clear, brush or stamp ops into a runtime or render texture on the render graph with blend, mask and clip; 1 on success, 0 when refused") \
    X(int32_t, texture_readback, (uint64_t target), "copies GPU-drawn pixels of a runtime texture back into its CPU pixel buffer (unpremultiplied); 1 on success, 0 when refused")

/* Pen and tablet state, injection and uncoalesced touch events (manual 04, "Pen and tablet input"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_PEN(X) \
    X(void, input_pen, (JagePenState* out), "current pen position and delta in pixels, pressure, radius, tilt, flags and frame edges") \
    X(void, input_inject_pen, (const JagePenState* state, uint32_t phase), "injects a pen sample with TouchPhase in phase, position and radius in pixels, and JAGE_PEN_* bits in flags into the host window") \
    X(uint32_t, input_touch_event_count, (void), "uncoalesced pointer and touch events captured during the current input frame") \
    X(int32_t, input_touch_event_at, (uint32_t index, JageTouchState* out), "one uncoalesced pointer or touch event of the current input frame into out; 1 when index is in range") \
    X(void, input_inject_touch_sample, (uint32_t id, uint32_t phase, float x, float y, float pressure, float radius), "injects a touch contact with pressure and contact radius in pixels into the host window")

/* The project packages of the running game (manual 45, "The closure at run time"), appended at the end of JageApi. */
#define JAGE_ABI_PACKAGES(X) \
    X(uint32_t, packages_closure, (char* out, uint32_t capacity), "the game's project packages in closure order as lines name, version and prefix joined by one space, each ending in a line feed: in play from the project's lock, in a built game from its signed manifest's player.packages; the full length, nothing written when capacity is shorter")

/* AR camera exposure cap and telemetry (manual 40, "Exposure cap"), appended at the end of JageApi. */
#define JAGE_ABI_AR_EXPOSURE(X) \
    X(int32_t, ar_set_max_exposure_ms, (JageWorld* world, float max_exposure_ms), "sets the session's maximum camera exposure in ms (0 uncapped); 1 on ok, 0 when unsupported or no session") \
    X(int32_t, ar_camera_exposure, (JageWorld* world, int64_t* ns, float* out), "reads camera exposure telemetry: ns[5] requested_max_ns, applied_max_ns, min_ns, max_ns, last_exposure_ns; out[4] cap_supported, iso, max_iso, exposure_offset; 0 without a session")
/* UI document logical name / source path (manual 13, 26), appended at the end of JageApi (row 720). */
#define JAGE_ABI_UI_DOCUMENT_NAME(X) \
    X(void, ui_document_set_name, (uint64_t doc, const char* name, uint32_t length), "sets a UI document's source path or logical name for diagnostics and development annotation picks")

/* Development annotation overlay and inbox capture (manual 26, "Development annotations"), appended at the end of JageApi (rows 721 to 724). */
#define JAGE_ABI_ANNOTATE(X) \
    X(int32_t, annotate_available, (void), "1 when development annotations are enabled in this run, 0 in release players and servers") \
    X(int32_t, annotate_open, (uint32_t flags), "opens the development annotation overlay and freezes simulation at the next frame; JAGE_ANNOTATE_REFUSED in release players") \
    X(int32_t, annotate_capture, (const char* request_json, uint32_t request_len, uint32_t flags), "queues a programmatic development annotation capture (JSON with category, summary, pins, strokes); JAGE_ANNOTATE_REFUSED in release players") \
    X(uint32_t, annotate_event, (uint32_t* kind, char* out, uint32_t capacity), "pops the oldest annotation event (JAGE_ANNOTATE_EVENT_SAVED or _FAILED) and its path/detail into out; returns required bytes, 0 when none")

/* Sprites and sorting layers (manual 46, "Scripts"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_SPRITES(X) \
    X(int32_t, sprite_info, (uint64_t sprite, JageSpriteInfo* out), "a sprite sub-asset's, an alias's, a Single texture's or a runtime sprite's texture, rect, pivot, pixels per unit and border into out; 0 when the id names no sprite, or a runtime sprite's texture is gone or no longer holds its rect") \
    X(uint64_t, sprite_create, (uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height, float pivot_x, float pivot_y, float pixels_per_unit, const uint32_t* border), "a runtime sprite over a runtime, render or asset texture: the rect in texels from its bottom-left corner, border null or left, bottom, right, top; its id, 0 when refused or without a renderer") \
    X(void, sprite_destroy, (uint64_t sprite), "frees a runtime sprite and its page") \
    X(uint32_t, sorting_layer_count, (void), "the project's sorting layers") \
    X(uint32_t, sorting_layer_at, (uint32_t rank, uint32_t* id, char* name, uint32_t capacity), "the layer at a rank: its id into id, its name into name; the name's full length, 0 past the last rank") \
    X(int32_t, sorting_layer_rank, (uint32_t id), "a layer id's rank, -1 for an id the project does not list") \
    X(uint64_t, sprites_preload, (const uint64_t* ids, uint32_t count), "pins sprites and atlases and binds them ahead of their first frame (Renderer::preload_sprites); a handle") \
    X(uint32_t, sprites_preload_state, (uint64_t handle), "the handle's ids not bound yet") \
    X(void, sprites_preload_release, (uint64_t handle), "takes the handle's pins off (Renderer::release_preloaded_sprites)")

/* Scene UI documents and the native UI readers (manual 13, "UI documents in a scene"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_UI_SCENE_DOCUMENTS(X) \
    X(uint64_t, ui_document_of_entity, (JageWorld* world, uint64_t entity), "the document of an entity's UiDocument component, made at once when none stands; 0 without the component, for a disabled entity or a markup that does not resolve") \
    X(int32_t, ui_panel_settings_read, (const char* json, uint32_t length, JageUiPanel* panel, int32_t* sort_order, char** text, uint32_t* text_length), "reads a jage-panel-settings file into the panel and its sort order; the owned text of text_length bytes holds lines name, theme and font (tab separated family, path, id, label), or the reason when it answers 0; free text with memory_free") \
    X(uint32_t, ui_stylesheet_resolve_urls, (const char* uss, uint32_t length, const char* folder, uint32_t folder_length, char** text), "the stylesheet with each relative url() below its folder written as url(\"asset:<path>\"); the owned text's length, free it with memory_free") \
    X(uint64_t, ui_scene_documents, (uint64_t* out, uint32_t capacity, uint32_t* count), "every scene document as document, entity and the serial of its markup's last load, three values each up to capacity values; count the documents; answers a serial that moves when one is made, loads its markup or ends") \
    X(int32_t, ui_scene_document_reset, (uint64_t document), "a scene document loads its markup again into a fresh tree, same id; 0 for an id that names none")

/* Skin shading material profile and string properties (manual 15, "Skin shading"), appended at the end of JageApi. */
#define JAGE_ABI_SKIN(X) \
    X(int32_t, material_set_string, (uint64_t material, const char* name, uint32_t name_length, const char* value, uint32_t value_length), "sets a string property on a material (diffusion_profile, thickness_map); 0 when the shader has none") \
    X(uint32_t, material_get_string, (uint64_t material, const char* name, uint32_t name_length, char* out, uint32_t capacity), "reads a string property on a material into out; returns the full length, 0 when empty or unknown") \
    X(int32_t, diffusion_profile_bind, (const char* key, uint32_t key_length, const char* json, uint32_t json_length), "binds a jage-diffusion-profile JSON under key on the active renderer; 0 when it does not parse")

/* Runtime texture uploads by block with a completion (manual 15, "Runtime textures"), appended at the end of JageApi. */
#define JAGE_ABI_TEXTURE_UPLOADS(X) \
    X(uint64_t, texture_apply_block, (uint64_t texture, uint32_t x, uint32_t y, uint32_t width, uint32_t height), "stages the block's texels in one copy, with width or height 0 the texels written since the last apply; the upload for texture_upload_done, 0 for an unknown texture or a refused upload") \
    X(int32_t, texture_upload_done, (uint64_t upload), "1 once the GPU copies of the upload and of every one before it have completed, read at a frame start, and -1 for one whose copy never ran (a refused submit, a lost device); 1 without a renderer and for an upload of a renderer since replaced")

/* Navigation (manual 47, "C#"), appended at the end of JageApi: a query is profile, extents[3] (null or zero: the snap), areas (0: all)
   and max_nodes (0: the settings'); points are three floats, outputs go into caller buffers, the same bits as the C++ API. */
#define JAGE_ABI_NAVIGATION(X) \
    X(int32_t, nav_sample, (JageWorld* world, const float* point, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, float* out, uint64_t* polygon), "the nearest polygon within the box (navigation::sample): its point into out[3], its stable id into polygon; 0 when none or without a mesh") \
    X(uint32_t, nav_find_path, (JageWorld* world, const float* from, const float* to, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, float* corners, uint32_t capacity, uint32_t* result), "a path (navigation::find_path): up to capacity corners, three floats each, into corners; result[4] partial, truncated, corners written, polygons; answers the NavStatus (1 Complete, 2 NoPath, 3 NoMesh)") \
    X(int32_t, nav_raycast, (JageWorld* world, const float* from, const float* to, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, float* out, uint64_t* polygon), "walks the surface along the segment (navigation::raycast): out[8] hit (1 or 0), t, point (3), the wall's normal (3); the last polygon's stable id into polygon; 0 without a polygon under from or without a mesh") \
    X(int32_t, nav_random_point, (JageWorld* world, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, uint64_t* generator, float* out, uint64_t* polygon), "an area-weighted point (navigation::random_point) drawn from the generator state generator[6] (key0, key1, entity, index, block, position of core::RngState), which it advances; the point into out[3], its polygon's stable id into polygon; also on ground no walk reaches (nav_random_reachable_point); 0 when none") \
    X(int32_t, nav_request_path, (JageWorld* world, uint64_t entity, const float* from, const float* to, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, uint64_t tick), "the entity's NavPath row as a pending request of that tick (UINT64_MAX: the step nav.requests serves next), replacing a pending one (navigation::request_path); 0 for an entity that is not alive") \
    X(int32_t, nav_take_path, (JageWorld* world, uint64_t entity, float* corners, uint32_t capacity, uint32_t* result), "copies a served NavPath row's corners, up to capacity, three floats each (navigation::take_path); result[5] status, partial, truncated, corners written, polygons; 0 while Pending or without the row") \
    X(int32_t, nav_set_destination, (JageWorld* world, uint64_t entity, const float* point), "gives the entity a destination, adding NavAgent and NavPath when it has none (navigation::set_destination); 0 for an entity that is not alive or from a chunk call without the rows") \
    X(int32_t, nav_warp, (JageWorld* world, uint64_t entity, const float* point), "puts the agent on the nearest polygon within its profile's snap box of point at once and forgets its corridor (navigation::warp); 0 without such a polygon or without NavAgent") \
    X(int32_t, nav_stop, (JageWorld* world, uint64_t entity), "clears the agent's destination and corridor and stops it where it stands (navigation::stop); 0 without NavAgent") \
    X(int32_t, nav_random_reachable_point, (JageWorld* world, const float* from, float radius, uint32_t profile, const float* extents, uint64_t areas, uint32_t max_nodes, uint64_t* generator, float* out, uint64_t* polygon), "an area-weighted point within radius metres (xz) of from that a walk inside that circle reaches (navigation::random_reachable_point), drawn from generator[6] as nav_random_point; 0 without such ground")

/* Vegetation cells of the resident chunks and the source's statistics (manual 48, "C#"; manual 22), appended at the end of JageApi. */
#define JAGE_VEGETATION_STATS 21u
#define JAGE_ABI_VEGETATION(X) \
    X(int32_t, vegetation_set_cells, (int32_t chunk_x, int32_t chunk_z, uint32_t x, uint32_t z, uint32_t width, uint32_t height, const uint32_t* cells), "writes width * height cell words (row-major, byte 0 type, 1 density, 2 growth, 3 bits) at quad (x, z) of a resident chunk of the drawn vegetation; the change lives while the chunk streams; 1 when written, 0 when refused (the reason a Warning) or nothing draws cells") \
    X(int32_t, vegetation_get_cells, (int32_t chunk_x, int32_t chunk_z, uint32_t x, uint32_t z, uint32_t width, uint32_t height, uint32_t* out), "reads width * height cell words of a resident chunk into out; 1 when read, 0 when refused (the reason a Warning) or nothing draws cells") \
    X(uint32_t, vegetation_stats, (uint64_t* out, uint32_t capacity), "the vegetation source's statistics of its last frame into out, up to capacity values in JAGE_VEGETATION_STATS order: slots, grown slots, blocks, caster blocks, draws, caster draws, instances, casters, grown blocks, frames, gpu, dispatched, blocks grown, pages uploaded this frame, waiting blocks, bytes uploaded this frame, pages uploaded, bytes uploaded, occlusion tested blocks, occluded blocks, occluded instances; the values it has (JAGE_VEGETATION_STATS), 0 when nothing draws cells")


/* In-process SimulatedLink on the stepped network clock (manuals 25 and 27), appended at the end of JageApi. */
#define JAGE_ABI_NET_SIMULATED(X) \
    X(int32_t, net_connect_simulated, (JageWorld* world, const char* endpoint, uint32_t length, const double* outgoing, const double* incoming, uint64_t seed), "a client connects to an in-process server through a SimulatedLink on the session clock; outgoing[10] and incoming[10] hold latency_ms, jitter_ms, loss, burst_loss, burst_length, duplicate, reorder, reorder_ms, bandwidth_kbps and queue_bytes (null incoming copies outgoing); 0 when refused") \
    X(int32_t, net_simulated_link_profile, (JageWorld* world, const double* outgoing, const double* incoming), "updates outgoing[10] and incoming[10] SimProfile parameters on a client's active SimulatedLink (null incoming copies outgoing); 0 when the world has none or a value is out of range") \
    X(int32_t, net_simulated_link_stats, (JageWorld* world, uint64_t* outgoing, uint64_t* incoming), "copies a client's SimulatedLink datagram counters into outgoing[7] and incoming[7] (sent, delivered, lost, burst_lost, duplicated, reordered, queue_dropped); 0 when the world has no simulated link")

/* Live quality tier and change state (manual 15, "Changing the tier without a restart"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_QUALITY_TIER(X) \
    X(uint32_t, quality_tier, (char* out, uint32_t capacity), "the active quality tier name into out; returns the UTF-8 byte count, 0 without a quality host") \
    X(uint32_t, quality_tiers, (char* out, uint32_t capacity), "the profile's offered quality tier names separated by newlines into out; returns the UTF-8 byte count, 0 without a quality host") \
    X(int32_t, quality_set_tier, (const char* tier, uint32_t length), "queues a live tier change over the same game, player and command-line layers; 0 when unknown or without a quality host") \
    X(int32_t, quality_change_pending, (void), "1 while a live tier or variant/resource key change is queued or warming up and has not yet committed, 0 otherwise")

/* Navigation rows after the first navigation group (manual 47, "C#"; manual 22), appended at the end of JageApi. */
#define JAGE_ABI_NAVIGATION_APPENDED(X) \
    X(int32_t, nav_bake, (JageWorld* world), "bakes the world's static colliders, modifiers and water at its NavSettings into run-time tiles that replace its meshes (navigation::bake_world); 0 with an Error naming the reason") \
    X(int32_t, nav_complete_link, (JageWorld* world, uint64_t entity), "ends the Script traversal of the agent's link: it lands at the link's end in the next nav.move, which records NavLinkLeft (navigation::complete_link); 0 when the agent is not on a Script link") \
    X(int32_t, nav_link_state, (JageWorld* world, uint64_t entity, float* out, uint64_t* link, uint32_t* info), "the link the agent is on (NavAgent state OnLink): out[6] its start and end, link its NavLink entity (0 for a door link), info[3] kind, traverse and 1 once complete_link ended it; 0 when the agent is on no link")

/* Inspector buttons and method conditions of the entering unit's types (manual 14, "Inspector attributes"), appended at the end of JageApi. */
#define JAGE_ABI_INSPECTOR(X) \
    X(int32_t, inspector_method_register, (const char* type, const char* method, JageInspectorFn fn), "registers a button or condition method of a schema type under the entering unit, which releases it at unload; 1 when accepted, 0 when refused")

#define JAGE_ABI_SURFACE_AUDIO(X) \
    X(uint32_t, terrain_contact, (double x, double z, uint8_t* layers, float* weights), "presentation only: resident terrain paint at absolute world x,z into four layer indices and four weights, returns count or zero on a hole or miss") \
    X(uint32_t, audio_surface_mix, (uint32_t count, const float* weights, const uint32_t* cues, const float* gains, float moisture, uint32_t* ids, float* levels), "presentation only: one to four weights with dry, damp and wet cue ids and gains per weight, up to eight merged cue ids and linear levels out, returns count")

#define JAGE_ABI_PARTICLE_GRAPH(X) \
    X(int32_t, graph_property, (JageWorld* world, uint64_t entity, uint64_t property, uint32_t op, uint32_t type, void* data, uint32_t size), "exposed ParticleGraph property by interned id or name: 0 has, 1 read, 2 set, 3 reset; graph property type, byte size and data (double lanes, uint64 asset, CurveKey array or ParticleGradientKeys); 0 refused, else 1 plus curve key count on a curve read") \
    X(int32_t, graph_event, (JageWorld* world, uint64_t entity, uint64_t name), "send the named graph event at the next update, except OnPlay and OnStop; 0 refused") \
    X(int32_t, graph_alive, (JageWorld* world, uint64_t entity, uint32_t system), "presentation only: live count in a graph system or across all for UINT32_MAX; -1 refused")

/* Asynchronous read-back of a runtime texture (manual 15, "Drawing into textures"), appended at the end of JageApi. */
#define JAGE_ABI_TEXTURE_READBACK_ASYNC(X) \
    X(uint64_t, texture_readback_request, (uint64_t target, int32_t x, int32_t y, int32_t width, int32_t height), "queues an asynchronous read-back of a runtime texture (whole when all four rect values are 0, else the positive rect in top-down texels); returns a non-zero request id or 0 when refused") \
    X(int32_t, texture_readback_poll, (uint64_t request, uint32_t* out_width, uint32_t* out_height, void** out_data, uint64_t* out_bytes), "polls an asynchronous runtime texture read-back without waiting on the GPU: 0 in flight, 1 ready with owned top-down unpremultiplied RGBA8 bytes in out_data (freed with memory_free), -1 failed or unknown")

#define JAGE_ABI_NAV_GRAPH(X) \
    X(int32_t, nav_graph, (uint32_t kind, uint32_t width, const uint32_t* costs, uint32_t nodes, const uint32_t* edges, uint32_t edge_count, uint32_t goal, uint32_t* next, uint64_t* distance, uint32_t start, uint32_t turns, uint32_t* path, uint32_t capacity, uint32_t* length), "builds a grid, axial hex or directed point flow field from entry costs and edge triples, optionally writing a path and its full length (manual 47)")

#define JAGE_ABI_SERVER_OPTIONS(X) \
    X(int32_t, net_server_options, (JageWorld* world, const char* json, uint32_t length), "sets a hosted server's transport options from JSON before it listens (manual 29), 0 on refusal")
/* Large-world lag compensation, server world space, and floating origin (manual 18, 27), appended at the table's end. */
#define JAGE_ABI_LARGE_WORLD(X)                                                                                             \
    X(int32_t, net_lag_raycast_world, (JageWorld* world, uint32_t tick, float fraction, const double* origin, const double* direction, double max_distance, uint64_t ignore, uint64_t* hit, double* hit_data, uint32_t* zone), "server: lag compensation in double world coordinates at a tick and fraction; hit_data[4] is distance and world point") \
    X(uint32_t, net_lag_overlap_world, (JageWorld* world, uint32_t tick, float fraction, const double* center, double radius, uint64_t ignore, uint64_t* out, uint32_t capacity), "server: entities whose rewound hit volume overlaps a world-space sphere at a tick and fraction; returns full count, writes up to capacity") \
    X(int32_t, net_lag_position_world, (JageWorld* world, uint32_t tick, float fraction, uint64_t entity, double* out), "server: rewound double world position of an entity at a tick and fraction into out[3]; 0 when absent") \
    X(int32_t, net_server_set_world_space, (JageWorld* world, uint32_t space), "server: sets the world coordinate space (0 Local, 1 Flat, 2 Geodetic) sent in Welcome and used by interest and lag compensation; 0 when not a server") \
    X(int32_t, geo_origin_attach, (JageSim* sim, uint32_t space, const double* start, double shift_distance), "attaches a floating origin to a simulation (space 1 Flat, 2 Geodetic), released when the world is destroyed; 1 on success") \
    X(int32_t, geo_origin_set_focus, (JageWorld* world, uint64_t entity), "sets the focus entity of the world's floating origin (0 for none); 1 when the world has an origin") \
    X(int32_t, geo_origin_request, (JageWorld* world, const double* position), "requests the world's floating origin to move to position[3] at the next base step; 1 when the world has an origin") \
    X(int32_t, geo_origin_sync_transforms, (JageWorld* world), "syncs every root WorldPosition to Transform relative to the world's SceneOrigin or attached floating origin; 1 on success") \
    X(int32_t, geo_origin_to_world, (JageWorld* world, const float* local, double* out), "converts a render-frame position local[3] to double world coordinates out[3] using the world's SceneOrigin; 1 on success") \
    X(int32_t, geo_origin_to_local, (JageWorld* world, const double* pos, float* out), "converts a double world position pos[3] to render-frame float coordinates out[3] using the world's SceneOrigin; 1 on success") \
    X(int32_t, geo_origin_pose_to_world, (JageWorld* world, const float* pose, double* out), "converts a render-frame pose (position[3], rotation[4]) to the ecef[3] and rotation[4] of a WorldPosition into out[7] using the world's SceneOrigin; 1 on success") \
    X(int32_t, physics_raycast_world, (JageWorld* world, const double* origin, const float* direction, double max_distance, uint32_t layers, uint32_t flags, uint64_t ignore, uint64_t* hit_entities, double* hit_point_dist, float* hit_normal), "raycast in double world coordinates; hit_entities[2] is collider and body, hit_point_dist[4] is distance and world point, hit_normal[3] is world normal") \
    X(int32_t, physics_sweep_world, (JageWorld* world, uint32_t shape, const float* size, const float* rotation, const double* origin, const float* direction, double max_distance, uint32_t layers, uint32_t flags, uint64_t ignore, uint64_t* hit_entities, double* hit_point_dist, float* hit_normal), "shape sweep in double world coordinates; outputs as physics_raycast_world") \
    X(uint32_t, physics_overlap_world_snapshot, (JageWorld* world, uint32_t shape, const float* size, const float* rotation, const double* center, uint32_t layers, uint32_t flags, uint64_t ignore, void** data), "collider entities overlapped in double world coordinates; owned array of uint64_t ids released with memory_free") \
    X(void, physics_velocity_at_world, (JageWorld* world, uint64_t body, const double* point, float* out), "velocity of a body's material at a double world point point[3] into out[3]") \
    X(int32_t, physics_force_at_world, (JageWorld* world, uint64_t body, uint32_t mode, const float* force, const double* point), "applies a force or impulse at a double world point point[3]; 1 on success")

#define JAGE_ABI_UI_NAVIGATION(X) \
    X(int32_t, ui_document_modal, (uint64_t document, int32_t modal, int32_t write), "gets or sets (write 1) whether a visible screen panel blocks input to lower panels")

#define JAGE_ABI_ACHIEVEMENTS(X) \
    X(uint32_t, achievement_command, (uint32_t operation, const char* text, uint32_t length, double value, uint64_t token, char** output), "optional framework achievements: changes, user binding, sync and provider requests. For snapshots returns the owned UTF-8 byte count, free with memory_free (manual 51)")

typedef int32_t (*JageMenuFn)(uint32_t event, const char* id, uint32_t length, uint64_t document, uint64_t args);
#define JAGE_ABI_MENUS(X) \
    X(uint64_t, menu_command, (uint32_t operation, const char* text, uint32_t length, uint64_t value, JageMenuFn callback), "optional framework menu stack: attach, register, push, replace, pop, pop-to, clear, back, depth, pause, start and pause screen (manual 51)")

typedef void (*JageSettingFn)(uint32_t event, const char* json, uint32_t length);
#define JAGE_ABI_SETTINGS(X) \
    X(int32_t, setting_command, (uint32_t operation, const char* key, uint32_t size, const char* text, uint32_t length, JageSettingFn callback), "optional framework settings: attach, register, inspect, set, reset, apply, revert, pending, save and detach (manual 51)")

#define JAGE_ABI_REPORTS(X) \
    X(int32_t, report_configure, (const char* url, uint32_t length, int32_t self_hosted_eu, int32_t consent), "configure the player report queue, zero consent withdraws and clears it, 1 on success") \
    X(int32_t, report_submit, (const char* category, const char* text, uint32_t size, const char* scene, uint32_t length, const float* position, const uint8_t* rgba, uint32_t bytes, uint32_t width, uint32_t height, int32_t confirmed, char* id), "queue a confirmed report with position[3] and optional top-down RGBA8, 1 and id[32] on success") \
    X(int32_t, report_enabled, (void), "1 for an opted-in player with a working report queue") \
    X(uint32_t, report_pending, (void), "the number of reports awaiting delivery")

#define JAGE_ABI_PRIVACY(X) \
    X(int32_t, fatal_exit, (const char* kind, uint32_t length), "request a player fatal exit, first reason wins, 1 when accepted") \
    X(uint32_t, player_privacy, (const char* operation, const char* data, uint32_t length, char* out, uint32_t capacity), "player notice or optional framework privacy action, result length in UTF-8 bytes")

typedef int32_t (*JagePlatformFn)(uint32_t operation, const char* key, uint32_t length, const uint8_t* bytes, uint32_t size, uint32_t* count, void** data);
#define JAGE_ABI_PLATFORM_SERVICES(X) \
    X(int32_t, framework_platform, (const char* json, uint32_t length, const uint8_t* bytes, uint32_t size, JagePlatformFn gateway, uint32_t* count, void** data), "optional framework accounts, store, messages and save storage, owned reply freed by memory_free (manual 51)")

#define JAGE_ABI_PHYSICAL_ANIMATION(X) \
    X(int32_t, physics_apply_hit, (JageWorld* world, uint64_t character, const uint8_t* bone, uint32_t length, const float* point, const float* impulse), "release the named bone group and queue a world point impulse, zero on refusal")

#define JAGE_ABI_UI_COMPONENT_BINDINGS(X) \
    X(int32_t, ui_document_bind_component, (uint64_t document, const char* path, uint32_t path_length, JageWorld* world, uint64_t entity, uint64_t component, const char* field, uint32_t field_length, int32_t writable), "binds an exact document path to a live entity component schema field; 0 when the document, entity, component or field is unavailable or a writable field is read-only") \
    X(int32_t, ui_document_unbind_component, (uint64_t document, const char* path, uint32_t path_length), "removes one component-field binding so the exact path uses the document's JSON source again; 0 when none was bound")

#define JAGE_ABI_RELAY(X) \
    X(int32_t, net_relay_listen, (JageWorld* world, uint64_t self), "listen for authenticated relay peers alongside loopback") \
    X(int32_t, net_relay_grant, (JageWorld* world, uint64_t peer, uint8_t* token, uint32_t size), "admit the authenticated peer and write a 1024 byte grant for that peer alone") \
    X(int32_t, net_relay_connect, (JageWorld* world, uint64_t self, uint64_t owner, const uint8_t* token, uint32_t size), "join the authenticated owner with its grant") \
    X(int32_t, net_relay_feed, (JageWorld* world, uint64_t peer, const uint8_t* bytes, uint32_t size), "receive a datagram from an admitted peer") \
    X(uint32_t, net_relay_take, (JageWorld* world, uint64_t* peer, uint8_t* bytes, uint32_t capacity), "take one outbound datagram with its destination, 0 for none") \
    X(int32_t, net_relay_quality, (JageWorld* world, uint64_t peer, int32_t ping_ms, int32_t loss_ppm, uint32_t pop), "record relay ping, loss in parts per million and point of presence") \
    X(void, net_relay_revoke, (JageWorld* world, uint64_t peer), "discard queued traffic and disconnect the peer") \
    X(uint32_t, net_relay_udp, (JageWorld* world, const char* endpoint, uint32_t size), "offer or try authenticated direct UDP, returning the bound port or zero") \
    X(int32_t, net_relay_route, (JageWorld* world, uint64_t peer), "0 for closed, 1 for relay or probing, 2 for direct UDP")

#define JAGE_ABI_VOICE(X) \
    X(int32_t, net_voice_relay, (JageWorld* world, int32_t enabled), "enable or disable voice relay on a server world") \
    X(int32_t, net_voice_route, (JageWorld* world, int32_t speaker, int32_t listener, int32_t enabled), "allow or block a speaker for one listener on the server") \
    X(int64_t, voice_chat, (JageWorld* world, uint32_t operation, int32_t value, double seconds, const char* device, uint32_t length), "voice chat start, stop, frame, speaking, bytes, concealment and input settings (manual 30)") \
    X(uint32_t, voice_devices, (char** text), "microphone ids and names as owned UTF-8 JSON, free with memory_free")

/* Local sequence playback and game action sources (manual 54). */
#define JAGE_ABI_SEQUENCE(X) \
    X(uint64_t, sequence_play, (JageWorld* world, uint64_t asset, uint64_t director, double rate, int64_t start_ns, uint32_t wrap, const char* settings, uint32_t length, uint64_t cookie, JageSequenceNotifyFn notify, uint64_t* out_world), "plays an asset or director, returning its serial or zero, and reports signals and completion on the main thread") \
    X(int32_t, sequence_control, (uint64_t world_id, uint64_t serial, uint32_t operation, double rate, int64_t time_ns), "pause, resume, seek, skip, stop, change rate or advance a single handle by exact nanoseconds") \
    X(uint32_t, sequence_status, (uint64_t world_id, uint64_t serial, int64_t* position, int64_t* duration, double* rate), "reads one play and returns its state or zero when absent") \
    X(uint64_t, sequence_binding, (uint64_t world_id, uint64_t serial, uint64_t director, uint32_t scope, const char* name, uint32_t length), "the live entity a binding name resolves to in a play's scope, or in a simulation director's when serial is zero; zero when unbound") \
    X(int32_t, sequence_actions, (uint64_t cookie, const char* declarations, uint32_t length, JageSequenceActionFn call), "installs a generated game action source as one unit or removes it when call is null") \
    X(void, sequence_subtitles, (int32_t enabled, float scale, JageSequenceNotifyFn notify), "configure the subtitle presenter, null restores the built-in panel") \
    X(int32_t, sequence_signal, (JageWorld* world, uint32_t index, void* value, uint32_t size), "the index-th SequenceSignal of every simulation step of this frame in step order into value, zero past the end") \
    X(int32_t, sequence_simulation_action, (JageWorld* world, uint32_t index, void* value, uint32_t size), "the index-th SequenceAction of every simulation step of this frame in step order into value, zero past the end") \
    X(int32_t, sequence_input_held, (void), "nonzero while a sequence holds gameplay input") \
    X(int32_t, sequence_ready, (uint64_t world, uint64_t serial), "whether preparation has finished for a live sequence") \
    X(int32_t, sequence_release, (uint64_t world, uint64_t serial, const char* name, uint32_t length), "releases the current named custom wait")

/* One call into an engine module by the name of its service, and its snapshot twin (manual 22, "Module services"). */
#define JAGE_ABI_MODULE(X) \
    X(uint32_t, module_request, (JageWorld* world, const char* service, uint32_t service_length, const char* request, uint32_t length, char* out, uint32_t capacity), "a request to the service an engine module registered by name, JSON in and out; world may be null; returns the answer's length; a call for an answer that did not fit runs the request again, so one with an effect goes through module_request_snapshot; an unknown service answers ok false") \
    X(uint32_t, module_request_snapshot, (JageWorld* world, const char* service, uint32_t service_length, const char* request, uint32_t length, char** text), "one owned snapshot of module_request; exact byte length, free text with memory_free")

/* A hosted server's world and logins for its game (manual 33, "Hosted server"). */
#define JAGE_ABI_HOSTING(X) \
    X(uint64_t, session_capture_world, (JageWorld* world, uint64_t stored, void** data, uint64_t* capture), "the hosted server's streamed world as store operations, each three uint32 values (kind, key bytes, value bytes) and its bytes; stored: the last capture a commit stored, 0 for none, what later ones held is in this one again; returns the bytes and the capture's number, 0 when refused; owned data, free with memory_free") \
    X(int32_t, session_hold_admission, (JageWorld* world, uint64_t connection, const float* position), "1 when the ground at the position (three floats) is loaded and the connection's body may be spawned; 0 when its admission request went and comes back later, or was refused") \
    X(int32_t, session_patch, (JageWorld* world, const char* origin, uint32_t length), "starts a content patch of the hosted server from the origin, empty: the one of its settings; 0 with the reason in the log when none starts, how it ends is in the log")

#define JAGE_ABI_CAMERA(X) \
    X(int32_t, camera_state, (JageWorld* world, const char* name, uint32_t length), "sets the presentation camera state by its interned name, empty to use fallback rigs") \
    X(int32_t, camera_impulse, (JageWorld* world, uint64_t camera, float tx, float ty, float tz, float rx, float ry, float rz, int64_t duration_ns, uint32_t seed), "emits a seeded camera-space impact on a virtual camera carrying CameraImpulse")
/* Audio zones and reverb slots (manual 30, "Audio zones"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_ENVIRONMENT(X) \
    X(uint32_t, audio_environment, (char* out, uint32_t capacity), "presentation only: the listener's zone fold, the reverb slots and the listener's sends as JSON; the length the text needs") \
    X(uint32_t, audio_environment_snapshot, (char** text), "presentation only: one owned snapshot of audio_environment; exact byte length, free text with memory_free") \
    X(uint32_t, audio_zones_at, (double x, double y, double z, uint64_t* entities, float* weights, uint32_t capacity), "presentation only: the zones of the attached world that hold a point, in fold order, their entity ids and weights; returns the count, which may exceed capacity")

/* Physics materials and the contact log (manual 35, "Physics materials", "Contact log"), appended at the end of JageApi. */
#define JAGE_ABI_PHYSICS_MATERIAL(X) \
    X(int32_t, physics_material_of, (JageWorld* world, const JagePhysicsHit* hit, JagePhysicsMaterial* out), "the physics material of what a hit struck (physics::material_of): a collider's, a static record's or the terrain quad under the hit point, weight 1; 0 refused") \
    X(int32_t, physics_ground_material, (JageWorld* world, const float* position, uint64_t ground, JagePhysicsMaterial* out), "the material under a move's result (physics::ground_material): position[3] the capsule's lowest point, ground the body under it or 0 on a static block; 1 when it found ground, 0 none") \
    X(uint32_t, physics_terrain_materials, (JageWorld* world, double x, double z, JagePhysicsMaterial* out), "up to four terrain materials at absolute world x, z with bilinear weights over the quads around it, cut quads skipped, normalised (physics::terrain_materials); returns the count, 0 off the resident terrain") \
    X(uint32_t, physics_read_contacts, (JageWorld* world, uint64_t* cursor, JagePhysicsContact* out, uint32_t capacity, uint32_t* missed), "the contact log's records after *cursor into out, advancing it (physics::read_contacts); missed the records the ring dropped before this reader came; returns the count") \
    X(uint32_t, physics_active_contacts, (JageWorld* world, float min_tangential_speed, JagePhysicsContact* out, uint32_t capacity), "the pairs in contact sliding at least min_tangential_speed, fastest first, speed the normal and tangential_speed the planar speed at the kept point (physics::active_contacts, needs the log on); returns the full count") \
    X(void, physics_set_contact_log, (JageWorld* world, uint32_t capacity), "turns the contact log on with a ring of capacity records, or off with 0 (physics::set_contact_log)")

/* The surface table and its events (manual 30, "Surface table and events"), appended at the end of JageApi. Kinds: 0 footstep_walk,
   1 footstep_run, 2 land, 3 impact, 4 slide. A null world plays at once; else the event waits for the world's audio.surfaces frame. */
#define JAGE_ABI_SURFACE_SOUNDS(X) \
    X(uint32_t, audio_surface_load, (uint64_t table), "presentation only: loads a surface table asset (0: the project's assets/audio/main.surfacetable.json); 1 when it loaded") \
    X(uint32_t, audio_surface_play, (JageWorld* world, uint32_t kind, const char* surface, uint32_t surface_len, const float* position, float strength, float moisture), "presentation only: an event of a kind on a surface (empty: the table's default) at a position, strength a speed in m/s for a kind with a range in the table's kinds else the volume, moisture 0 to 1 (below 0: SurfaceSounds.Moisture); 1 queued or the voices started without a world") \
    X(uint32_t, audio_surface_play_hit, (JageWorld* world, uint32_t kind, const JagePhysicsHit* hit, float strength, float moisture), "presentation only: an event on the material under a physics hit (physics::material_of), at the hit's point; as audio_surface_play") \
    X(uint32_t, audio_surface_contact_at, (JageWorld* world, double x, double y, double z, uint64_t* surfaces, float* weights, uint32_t capacity), "presentation only: the surfaces under a point (interned surface names, a ray down and the terrain's blend) with weights; the count") \
    X(uint32_t, audio_surface_list, (char* out, uint32_t capacity), "presentation only: the loaded project table's surface ids as a JSON list; the length the text needs") \
    X(uint32_t, audio_surface_list_snapshot, (char** text), "presentation only: one owned snapshot of audio_surface_list; exact byte length, free text with memory_free") \
    X(void, audio_surface_moisture_set, (float moisture), "presentation only: the moisture of the events the engine raises itself, 0 dry to 1 wet") \
    X(float, audio_surface_moisture_get, (void), "presentation only: that moisture, 0 until set")

/* Audio rooms and portals (manual 30, "Rooms and portals"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_ROOMS(X) \
    X(uint64_t, audio_room_at, (double x, double y, double z, float* weight), "presentation only: the AudioRoom entity that holds a point in the attached world's fold (0 outside), its weight there into *weight") \
    X(uint32_t, audio_path_snapshot, (double x, double y, double z, char** text), "presentation only: the path of a source at a point to the listener (rooms, portals with crossings, length, diffraction, gains) as one owned JSON text; exact byte length, free text with memory_free")

/* Effect chains and impulse responses (manual 30, "Effect chains"), appended at the end of JageApi. A bus by its id (audio_bus_find). */
#define JAGE_ABI_AUDIO_EFFECTS(X) \
    X(int32_t, audio_effect_set, (uint32_t bus, const char* effect, uint32_t effect_len, const char* param, uint32_t param_len, float value, double seconds), "presentation only: a live parameter of a bus's effect, mix and bypass included, reached seconds from now without a chain swap (Engine::set_effect); 1 set, 0 unknown bus, effect or parameter") \
    X(int32_t, audio_effect_get, (uint32_t bus, const char* effect, uint32_t effect_len, const char* param, uint32_t param_len, float* out), "presentation only: that parameter's value into *out (Engine::effect); 1 known, 0 unknown") \
    X(int32_t, audio_bus_effects_set, (uint32_t bus, const char* json, uint32_t json_len), "presentation only: a bus's whole chain from a JSON list of effect entries (define_bus with the parsed effects: the same structure takes new values without a swap, another is built and swapped); 1 taken, 0 refused with the reason in the log") \
    X(uint64_t, audio_ir_load, (uint64_t asset), "presentation only: starts loading an impulse response asset of the project on the clip worker and returns at once; a handle for audio_ir_info, 0 refused") \
    X(int32_t, audio_ir_info, (uint64_t handle, float* out), "presentation only: out[0] the response's length in seconds and out[1] its channels once ready; 2 ready, 1 loading, 0 failed or unknown handle") \
    X(void, audio_ir_release, (uint64_t handle), "presentation only: forgets a handle of audio_ir_load; a load still running ends unheard")

#define JAGE_ABI_AUDIO_STREAM(X) \
    X(uint64_t, audio_play_stream, (const char* bus, uint32_t length, uint32_t channels, JageAudioFillFn fill, uint64_t token), "presentation only: play mono or stereo on a bus, empty for master. Each call, on the generators' own thread, fills count interleaved samples from frame first at rate. Null samples release the token. Zero on refusal") \
    X(uint64_t, audio_stream_underruns, (uint64_t voice), "presentation only: number of dry spells of this generated voice, zero for an unknown voice")

/* The gravity a world steps with (manual 35, "Played worlds"), appended at the end of JageApi. */
#define JAGE_ABI_PHYSICS_GRAVITY(X) \
    X(void, physics_gravity, (JageWorld* world, float* out), "the gravity a world steps with into out[3]: its PhysicsSettings', else the project's (settings.physics.gravity); null asks for the project's")

/* Traversal (manual 32, "Traversal"), appended at the end of JageApi; the layout of ids[7] and values[54] is manual 22's
   "Traversal" row. */
#define JAGE_ABI_TRAVERSAL(X) \
    X(int32_t, anim_traversal_find, (JageWorld* world, uint64_t entity, const float* forward, int32_t start, uint64_t* ids, float* values), "the entity's traversal looking along forward[3] (start 1 also starts it): action | refusal << 8 with ids and values filled; -1 for no world or entity") \
    X(int32_t, anim_traversal_cancel, (JageWorld* world, uint64_t entity), "cancels the running traversal: the capsule back to its motor where it is; 0 when none runs") \
    X(uint32_t, anim_traversal_events, (JageWorld* world, uint64_t entity, uint32_t* out, uint32_t capacity), "the last tick's traversal events, three words each (kind, action, refusal); the count, written up to capacity events")

/* What a joint carries and where it stands (manual 35, "Joints"), appended at the end of JageApi. */
#define JAGE_ABI_PHYSICS_JOINTS(X) \
    X(int32_t, physics_joint_state, (JageWorld* world, uint64_t joint, float* out), "a joint's state into out[3]: its position (Hinge degrees, Slider and Distance metres, else 0), the force in N and the torque in N m of the last step; 0 when the joint is not in the simulation")

/* The end of a run-time font (manual 13, "Fonts from C#"), appended at the end of JageApi. */
#define JAGE_ABI_UI_FONT_RELEASE(X) \
    X(int32_t, ui_font_release, (uint32_t face), "ends one use of a face ui_font_add gave; a face without a use frees its font, glyphs and pages 120 frames later; 0 for a face nobody uses")

/* Localised asset term resolution (manual 12, 13), appended at the end of JageApi. */
#define JAGE_ABI_LOCALIZED_ASSETS(X) \
    X(uint32_t, loc_resolve_asset_snapshot, (const char* key, uint32_t length, uint32_t kind, uint64_t* asset_id, uint32_t* flags, char** text), "resolves a LocalizedAsset term (kind 0=font 1=sprite 2=audio 3=video) through the asset store with fallback and diagnostics; exact byte length, free text with memory_free, 0xFFFFFFFF when unresolved") \
    X(int32_t, loc_reload_sources, (), "reloads the project's localisation sources from disk or mount and advances loc_version; 1 when every source loaded")

/* The head's pose for audio (manual 30, "Head tracking"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_HEAD(X) \
    X(void, audio_head_pose, (const float* pose, int32_t in_listener), "presentation only: the head in the listener's frame, rotation (x y z w) and position in metres; in_listener 1: the listener carries it already and only 5.1 and 7.1 clips turn; null ends the tracking")

/* Transitions, stingers and events of the music (manual 30, "Adaptive music"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_MUSIC(X) \
    X(int32_t, audio_music_transition, (uint32_t track, uint32_t sync, const char* marker, uint32_t length, float fade_out, float fade_in), "presentation only: the music changes to a track (0: to silence) at 0 now, 1 the next beat, 2 bar, 3 marker of this name (empty: any) or 4 the loop's end, the fades in seconds; 0 for an unknown track") \
    X(int32_t, audio_music_stinger, (uint64_t clip, const char* bus, uint32_t bus_length, float volume, uint32_t sync, const char* marker, uint32_t length, uint64_t frame), "presentation only: a clip once over the music at such a place, or with a frame on that event's; an empty bus: the track's; 0 without a clip or an output") \
    X(uint32_t, audio_music_events, (char** text), "presentation only: one owned snapshot of the music's events since the last call, a JSON array (kind beat, marker or track, track, bar, beat, marker, frame, ahead in seconds), while JAGE_AUDIO_MUSIC_EVENTS is on; exact byte length, free text with memory_free")

/* Voice-over lines (manual 30, "Voice-over"), appended at the end of JageApi. */
#define JAGE_ABI_AUDIO_LINES(X) \
    X(uint32_t, audio_say, (const char* term, uint32_t length, const char* bus, uint32_t bus_length, float volume, JageWorld* world, uint64_t entity, const float* place), "presentation only: the line of a localisation term in the player's language, its clip on a bus (empty: voice, else the master); an entity of an attached world: the voice follows it; place: x y z, min and max distance, the last two an entity's as well, null 2D; a speaker's line before ends; the line, 0 for a term without a text") \
    X(uint32_t, audio_line, (uint32_t what, uint32_t line, uint64_t entity, float* out), "presentation only: JAGE_AUDIO_LINE_* of a line; 1 done or known, 0 an ended or unknown line") \
    X(uint32_t, audio_lines, (uint32_t events, char** text), "presentation only: one owned JSON array, 0 the lines that play (line, term, speaker, language, text, started, silent, seconds, length), 1 the events since the last call (kind started, cue or ended, line, term, speaker, text); exact byte length, free text with memory_free")
#define JAGE_ABI_TERRAIN_LAYER(X) \
    X(uint32_t, terrain_layer_mask, (uint32_t index, float* rgba, float* depth), "presentation only, world layer index to four linear mask means or constants and material blend depth, returns 0 absent, 1 constants, 2 mask")
/* A switch in place on which the own body runs on (manual 27, "Switching servers"), appended at the end of JageApi. */
#define JAGE_ABI_NET_BORDER(X) \
    X(int32_t, net_switch_server_from, (JageWorld* world, const uint8_t* token, uint32_t length, uint32_t from), "net_switch_server with the old server's tick the travelling body is of (ZoneHandover.tick): the own body is predicted on through the gap and its commands after that tick go to the next server; 0 is net_switch_server. The next server's endpoint may stand behind the token's 1024 bytes")

/* Where a client draws its ghosts (manual 27, "Between two steps"), appended at the end of JageApi. */
#define JAGE_ABI_NET_DRAW(X) \
    X(int32_t, net_draw_between_steps, (JageWorld* world, int32_t on), "a client draws its ghosts between two steps (1) or where the last step left them (0) from the next frame on, below 0 only asks; the setting now, -1 for no client")

/* Voice chat opt-in replay ring buffer and spatial replay (manual 30, "Replay buffer"), appended at the end of JageApi. */
#define JAGE_ABI_VOICE_REPLAY(X) \
    X(uint32_t, voice_replay_pieces, (JageWorld* world, int32_t player, char** text), "presentation only: spoken pieces in the opt-in voice replay ring as an owned JSON array (speaker, start_frame, frame_count, seconds, loudness), player 0 for all opted-in speakers; free text with memory_free") \
    X(uint64_t, voice_replay, (JageWorld* world, int32_t player, uint32_t start_frame, uint32_t frame_count, uint64_t entity, const char* bus, uint32_t bus_length, float volume, float min_distance, float max_distance), "presentation only: replay a voice piece at an entity through the normal spatial path, separate from VoiceSpeaker; returns the voice handle, 0 if unavailable or evicted")

/* A client over a web session (manual 29, "Browser clients"), appended at the end of JageApi. */
#define JAGE_ABI_NET_WEB(X) \
    X(int32_t, net_connect_endpoint, (JageWorld* world, const char* endpoint, uint32_t endpoint_length, const uint8_t* token, uint32_t length), "a client connects with a connect token: over the web session of a wss://, ws:// or https:// endpoint, for any other endpoint over UDP to the token's own addresses; 0 when refused")

/* What moved the rows a loop walks (manual 22, "Changes inside a loop"), appended at the end of JageApi. */
#define JAGE_ABI_QUERY_LOOP(X) \
    X(uint32_t, query_rows_changed, (JageQuery* query, uint64_t since, char* out, uint32_t capacity), "what brought rows to the query's archetypes or took them away after a value the world's count of row changes had (the word behind world_live_slot's id), as text; the length the text needs, 0 when nothing did")

/* Pre-window game start gate (manual 26, "Start gate"), appended at the end of JageApi. */
#define JAGE_ABI_START_GATE(X) \
    X(int32_t, app_refuse_start, (const char* title, uint32_t title_length, const char* text, uint32_t text_length, int32_t exit_code, int32_t show_box), "ends startup from a StartGate BeforeWindow() method before any window opens; 1 when accepted inside a start gate, 0 otherwise")

/* A relay provider's own functions for the time the game thread stands (manual 25, "A peer that stands still"), called from any thread: the next
   waiting datagram of an admitted peer (its bytes, 0 for none), and one to send. Appended at the end of JageApi. */
typedef uint32_t (*JageRelayReceiveFn)(void* context, uint64_t* peer, uint8_t* bytes, uint32_t size);
typedef void (*JageRelaySendFn)(void* context, uint64_t peer, const uint8_t* bytes, uint32_t size);
#define JAGE_ABI_NET_EXCHANGE(X) \
    X(int32_t, net_relay_exchange, (JageWorld* world, JageRelayReceiveFn receive, JageRelaySendFn send, void* context), "the provider's functions the keep-alive thread moves the world's relay datagrams with; two nulls end it, no call runs once this returns; 0 without a relay")

/* The drops a baked river current lists (manual 37), appended at the end of JageApi. */
#define JAGE_ABI_WATER_DROPS(X) \
    X(uint32_t, water_flow_drops, (JageWorld* world, uint64_t entity, float* out, uint32_t capacity), "returns the drop count and copies at most capacity rows of foot xyz, width, height in metres and flow in cubic metres per second")

/* The streamed world a World belongs to (manual 41, "The world a game stands in"), appended at the end of JageApi. */
#define JAGE_ABI_STREAMED_WORLD(X) \
    X(uint32_t, scene_streamed_world, (JageWorld* world, uint32_t* state, char** text), "the streamed world a world belongs to, 0 for none: its name and, right behind it, its folder in the project as one owned text (null text only asks; free it with memory_free). state[3]: the number of its last change (0: none told), 1 with its ground in, the name's length")
/* The display name of an asset or a part of a file (manual 10, "Sub-assets"), appended at the end of JageApi. */
#define JAGE_ABI_ASSET_NAME(X) \
    X(uint32_t, asset_name_snapshot, (uint64_t asset, char** text), "one owned snapshot of the asset's name: for a part of a file its own name without its kind prefix, else the file name without extension; exact byte length, free text with memory_free")
/* The weather's cloud type (manual 38, "Cloud types"), appended at the end of JageApi. */
#define JAGE_ABI_CLOUD_TYPE(X) \
    X(int32_t, weather_cloud_type, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the weather's cloud type (manual 38, Cloud types) at a step into out[1]: 0 stratus, 1/3 stratocumulus, 2/3 cumulus, 1 cumulonimbus; the weather zones over point blended in, point null: the world's; 0 when the world has no Weather (out holds the default)")

/* Resolved custom stylesheet properties and in-place stylesheet reload (manual 13, 22), appended at the end of JageApi. */
#define JAGE_ABI_UI_CUSTOM_STYLE(X) \
    X(uint32_t, ui_element_custom_style, (uint64_t element, const char* property, uint32_t property_length, char* out, uint32_t capacity), "resolved custom stylesheet property (--name) on the element; 0xFFFFFFFF when unset; JAGE_UI_RELEASED_ELEMENT when released") \
    X(uint32_t, ui_element_custom_style_snapshot, (uint64_t element, const char* property, uint32_t property_length, char** text), "one owned snapshot of ui_element_custom_style; exact byte length, free text with memory_free; JAGE_UI_RELEASED_ELEMENT when released") \
    X(int32_t, ui_document_replace_style, (uint64_t document, const char* name, uint32_t name_length, const char* uss, uint32_t length), "replaces the last stylesheet of name in place or adds it, keeping cascade order and the element tree; 0 when the sheet does not parse, which keeps the old one") \
    X(uint32_t, ui_document_remove_style, (uint64_t document, const char* name, uint32_t name_length), "removes stylesheets of name from the document, never the default sheet; returns how many were removed")

/* Off-frame single-language localisation table load and replacement (manual 12, 22), appended at the end of JageApi. */
#define JAGE_ABI_LOC_TABLE_LOAD(X) \
    X(uint64_t, loc_load_table, (const char* code, uint32_t code_length, const char* source, uint32_t source_length, const char* path, uint32_t path_length), "starts loading one language table off the frame (source empty: every source holding code; path empty: each source folder); returns handle or 0 on refusal") \
    X(uint32_t, loc_load_table_status, (uint64_t handle, char* error_out, uint32_t error_capacity), "polls completed table loads and returns the handle state (0 invalid, 1 pending, 2 ready, 3 failed, 4 cancelled); writes any error UTF-8 into error_out") \
    X(int32_t, loc_load_table_cancel, (uint64_t handle), "cancels a pending language table load so it never replaces the active table; 1 cancelled, 0 not pending") \
    X(void, loc_load_table_release, (uint64_t handle), "forgets a handle of loc_load_table, cancelling it first if still pending")

/* The motor step with the side of a turn (manual 35, "Characters"), appended at the end of JageApi. */
#define JAGE_ABI_PHYSICS_MOTOR_TURN(X) \
    X(int32_t, physics_motor_step_turn, (JageWorld* world, uint64_t character, const float* input, uint32_t gait, int32_t jump, float dt), "physics_motor_step with the way round a turn takes: input[6] stick x, stick y, camera yaw in degrees, speed bonus, jump bonus, turn side; gait, jump and the answer as physics_motor_step")

/* Movement modifiers (manual 32, "Movement modifiers"), appended at the end of JageApi. */
#define JAGE_ABI_MOVE_MODIFIERS(X) \
    X(int32_t, move_put, (JageWorld* world, uint64_t figure, uint64_t modifier, const float* values, uint32_t seed), "puts a movement modifier on a figure: values[2] strength 0 to 1 and direction in degrees, null for 1 and 0; 0 when the figure is gone, the asset does not load or the figure holds 16 already") \
    X(int32_t, move_strength, (JageWorld* world, uint64_t figure, uint64_t modifier, float strength), "a new strength for a modifier on a figure, reached within its time to come in; 0 when it is not there or a component field holds its strength") \
    X(int32_t, move_take, (JageWorld* world, uint64_t figure, uint64_t modifier), "a modifier goes out over its own time; 0 when it is not on the figure") \
    X(float, move_share, (JageWorld* world, uint64_t figure, uint64_t modifier), "how strongly a modifier works now, its strength times how far it has come in; below 0 when it is not on the figure")
/* The switch of an animator's layer (manual 32, "Graphs"), appended at the end of JageApi. */
#define JAGE_ABI_ANIM_LAYER_ENABLED(X) \
    X(int32_t, anim_layer_enabled, (JageWorld* world, uint64_t entity, int32_t layer, int32_t on), "switches a layer on (1) or off (0), below 0 only asks; 1 while it is on. An off layer stands still, fires no event and keeps its weight; the base layer is always on")
/* Reactions with a direction (manual 32, "Reactions"), appended at the end of JageApi. */
#define JAGE_ABI_MOVE_REACTIONS(X) \
    X(int32_t, move_react, (JageWorld* world, uint64_t figure, uint64_t modifier, const float* values, int32_t from, uint32_t seed), "puts a reaction on a figure: values[4] the way of the force in the world, or with from 1 the place it comes from, then the strength 0 to 1; without a way it goes against the facing; 0 as move_put") \
    X(int32_t, move_break_off, (JageWorld* world, uint64_t figure), "ends the reactions on a figure for a dodge or a roll, control is back in the next tick; 0 while one of them does not allow it yet")

/* What a machine's player hears and sees of the starts and ends of parts (manual 32, "Movement modifiers"), appended at the end of JageApi. */
#define JAGE_ABI_MOVE_SIGNALS(X) \
    X(uint32_t, move_signals, (JageWorld* world, uint64_t* after, uint64_t* names, float* values, uint32_t capacity), "the signals a machine has shown since number *after: per signal names[2] figure and event, values[3] value, weight and 1 for a start or 0 for an end; returns how many there are, and writes them and the last number into *after when capacity holds them all")

/* The wind at a place with its gust fronts (manual 38, "Gust fronts"), appended at the end of JageApi. */
#define JAGE_ABI_WEATHER_GUSTS(X) \
    X(int32_t, weather_wind_at, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the wind at a world point at a step into out[5]: its velocity in m/s (3) with the gust front over the point and the weather zones over it, the gust's share 0 to 1 (0.5 on average), the ground's exposure (1 level, less in lee, more on ridges); 0 when the world has no Weather")
/* The gust at a world point (manual 38, "C#"), appended at the end of JageApi. */
#define JAGE_ABI_WEATHER_POINT_GUST(X) \
    X(float, weather_gust_at, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point), "the gust at a world point at a step, 0 to 1: the gustiness there times the share of the gust front over it, the weather zones over the point blended in; 0 when the world has no Weather")

/* Joysticks and the touch slots behind <Joystick>, <Touchscreen> and <Pointer> control names (manual 04, "Joysticks" and "Touch slots";
   manual 22), appended at the end of JageApi. */
#define JAGE_ABI_INPUT_CONTROLS(X) \
    X(void, input_joystick, (uint32_t index, JageJoystickState* out), "a joystick slot's stick, third axis, twist, hat and 16 buttons; at rest for an empty slot") \
    X(uint32_t, input_add_joystick, (void), "a virtual joystick's slot, 0xFFFFFFFF when every slot is taken") \
    X(void, input_remove_joystick, (uint32_t index), "removes a virtual joystick") \
    X(int32_t, input_inject_joystick, (uint32_t index, const JageJoystickState* state), "a virtual joystick's buttons (down) and axes; 0 unless the slot is virtual") \
    X(int32_t, input_touch_at_slot, (uint32_t slot, JageTouchState* out), "the finger in a touch slot, 0 to 9: it takes the lowest free slot when it lands and keeps it through the frame it lifts in; 0 for an empty slot") \
    X(int32_t, input_primary_touch, (JageTouchState* out), "the primary touch: the finger that landed with none down, through the frame it lifts in; 0 without one")

/* The terrain's relief near the camera (manual 42, "Relief"), appended at the end of JageApi. */
#define JAGE_ABI_TERRAIN_RELIEF(X) \
    X(uint32_t, terrain_layer_depth, (uint32_t index, float* depth, float* level), "presentation only: the metres a world terrain layer's mask heights move the drawn ground by near the camera, and the mask height that lies on the terrain's own surface; 0 without the terrain or the layer") \
    X(uint32_t, terrain_relief, (double x, double z, float* ground, float* height), "presentation only: the terrain's own height at absolute world XZ and the metres the drawn ground lies over it near the camera; 0 where no relief is drawn or its heights are not back from the GPU yet")
/* A ticketed connection behind the network simulator (manual 25, "Network simulator"), appended at the end of JageApi. */
#define JAGE_ABI_NET_SIMULATED_TOKEN(X) \
    X(int32_t, net_connect_token_simulated, (JageWorld* world, const uint8_t* token, uint32_t length, uint32_t switching, uint32_t from, const double* outgoing, const double* incoming, uint64_t seed), "net_connect_token (switching 0) or net_switch_server_from with its tick (switching 1) over UDP behind a SimulatedLink with SimProfile outgoing[10] and incoming[10] (null incoming copies outgoing); a later switch without profiles keeps them; 0 when refused")

/* The heights of the clouds and the land under them (manual 38), appended at the end of JageApi. */
#define JAGE_ABI_CLOUD_HEIGHTS(X) \
    X(int32_t, weather_cloud_heights, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the heights of the weather's clouds at a step into out[13]: the set height in metres with the day's rise, 1 where it counts from the ground and 0 from sea level, the thickness, the spread of the bases, the land's effect, the share of the peaks in cloud, the day's rise, then the second layer's cover, density, height, thickness and type, and the clouds' form (0 types, 1 field); the weather zones over the point blended in, a null point the world's; 0 without a Weather") \
    X(int32_t, weather_cloud_over, (JageWorld* world, uint64_t step, uint32_t base_hz, const float* point, float* out), "the clouds over a world point at a step into out[5]: the underside and the top in metres, the share of the sky the clouds cover there, the metres to the nearest cloud's outline, 0 under one, and how far that cloud stands at a summit, 0 to 1; where no cloud stands the heights are a cloud's that would; returns 1 under a cloud, 0 beside one and without a Weather. The same on every machine") \
    X(int32_t, weather_cloud_land, (JageWorld* world, double* out), "the land the clouds take their heights from into out[5]: the highest ground in metres, its x and z, the lowest ground and the most relief between a valley and the summits round it; 0 in a world without terrain")

/* The programs of what is drawn (manual 15, "Asking for a material's programs"), appended at the end of JageApi. */
#define JAGE_ABI_PROGRAMS(X) \
    X(uint32_t, material_programs, (uint64_t material), "presentation only: what the last frame drew a material with: 0 it drew none of it, 1 its own programs, 2 one of them could not be made, 3 one is in the making and a plain surface or nothing stands for it") \
    X(uint32_t, programs_in_making, (void), "presentation only: the shaders and pipelines asked for up to the last frame that are not made yet")

#define JAGE_ABI_DAYLIGHT(X) \
    X(int32_t, sky_daylight, (JageWorld* world, float* out), "sunrise, sunset in solar hours and noon height in degrees into out[3]. Both hours are -1 without a crossing. Returns 0 without a Sky, 1 for a normal day, 2 for polar day or 3 for polar night")

typedef struct JageApi {
    uint32_t version;   /* JAGE_ABI_VERSION */
    uint32_t size;      /* sizeof(JageApi) */
    uint64_t layout;    /* the layout hash of the lists above, compared by every module and the C# runtime */
/* Contacts of a clip (manual 32, "Contacts and carrying a clip"), appended at the end of JageApi. */
#define JAGE_ABI_CLIP_CONTACTS(X) \
    X(uint32_t, anim_clip_contacts, (const char* request, uint32_t length, char** text), "checks, solves or retargets a clip file by a JSON request (an array of strings: check, solve or retarget, then the arguments of that jage anim command); an owned JSON answer, or {error}: exact byte length, free text with memory_free")

#define JAGE_ABI_TABLE_FIELD(ret, name, params, doc) ret(*name) params;
    JAGE_ABI_FUNCTIONS(JAGE_ABI_TABLE_FIELD)
#undef JAGE_ABI_TABLE_FIELD
} JageApi;

/* A C++ gameplay module exports this (JAGE_GAMEPLAY_MODULE); flags: JAGE_ENTRY_RELOAD on a hot reload. */
#define JAGE_ENTRY_RELOAD 1u
typedef int32_t (*JageModuleEntryFn)(const JageApi* api, JageSim* sim, uint32_t flags);
#define JAGE_MODULE_ENTRY_SYMBOL "jage_module_entry"
typedef void (*JageModuleExitFn)(void);
#define JAGE_MODULE_EXIT_SYMBOL "jage_module_exit"
/* A client build's NativeAOT game library exports the same pair under these names (manual 28). */
typedef int32_t (*JageStartGateFn)(const JageApi* api);
#define JAGE_MODULE_START_GATE_SYMBOL "jage_module_start_gate"
#define JAGE_GAME_ENTRY_SYMBOL "jage_game_entry"
#define JAGE_GAME_EXIT_SYMBOL "jage_game_exit"
#define JAGE_GAME_START_GATE_SYMBOL "jage_game_start_gate"

#ifdef __cplusplus
}
#endif

JAGE_FP_STRICT_END
#endif
