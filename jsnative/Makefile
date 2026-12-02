PROJS_ROOT_DIR=..
include $(PROJS_ROOT_DIR)/make.inc

BUILD_DIR = $(SDK_DIR)
TARGET_DIR = $(BUILD_DIR)

# The mario VM sources live in the mario_js submodule at the browser repo
# root; only the browser-side natives (DOM/event/web/canvas bridges) live
# here. Everything is archived into one libmario.a so xBrowser links a
# single -lmario_jsn.
MARIO_VM = ../mario_js

NATIVE_PATH = $(MARIO_VM)/lang/js/native
NATIVES_PATH_BUILTIN = $(NATIVE_PATH)/builtin
NATIVES_PATH = $(NATIVE_PATH)/natives

CFLAGS += -I $(NATIVES_PATH_BUILTIN) \
	-I $(NATIVES_PATH) \
	-I $(MARIO_VM)/mario \
	-I natives \
	-MMD -MP

# VM core + JS compiler (see mario_js/Makefile and lang/js/lang.mk for the
# canonical object list; bin/ holds the standalone interpreter and is not
# part of the library).
VM_OBJS = \
	$(ARCH)/vm/mario/mario.o \
	$(ARCH)/vm/mario/lex/mario_lex.o \
	$(ARCH)/vm/mario/bcdump/bcdump.o \
	$(ARCH)/vm/mario/jit/mario_jit.o \
	$(ARCH)/vm/mario/jit/mario_jit_mem.o \
	$(ARCH)/vm/mario/jit/mario_jit_arm64.o \
	$(ARCH)/vm/lang/js/compiler.o

NATIVE_OBJS = \
	$(ARCH)/vm/lang/js/native/natives_all.o \
	\
	$(ARCH)/vm/lang/js/native/builtin/natives_builtin.o \
	$(ARCH)/vm/lang/js/native/builtin/Object/native_Object.o \
	$(ARCH)/vm/lang/js/native/builtin/Function/native_Function.o \
	$(ARCH)/vm/lang/js/native/builtin/Error/native_Error.o \
	$(ARCH)/vm/lang/js/native/builtin/Number/native_Number.o \
	$(ARCH)/vm/lang/js/native/builtin/BigInt/native_BigInt.o \
	$(ARCH)/vm/lang/js/native/builtin/ArrayBuffer/native_ArrayBuffer.o \
	$(ARCH)/vm/lang/js/native/builtin/DataView/native_DataView.o \
	$(ARCH)/vm/lang/js/native/builtin/TypedArray/native_TypedArray.o \
	$(ARCH)/vm/lang/js/native/builtin/String/native_String.o \
	$(ARCH)/vm/lang/js/native/builtin/Array/native_Array.o \
	$(ARCH)/vm/lang/js/native/builtin/Promise/native_Promise.o \
	$(ARCH)/vm/lang/js/native/builtin/Map/native_Map.o \
	$(ARCH)/vm/lang/js/native/builtin/Set/native_Set.o \
	$(ARCH)/vm/lang/js/native/builtin/Symbol/native_Symbol.o \
	$(ARCH)/vm/lang/js/native/builtin/Proxy/native_Proxy.o \
	$(ARCH)/vm/lang/js/native/builtin/Reflect/native_Reflect.o \
	$(ARCH)/vm/lang/js/native/builtin/WeakRef/native_WeakRef.o \
	$(ARCH)/vm/lang/js/native/builtin/FinalizationRegistry/native_FinalizationRegistry.o \
	$(ARCH)/vm/lang/js/native/builtin/SharedArrayBuffer/native_SharedArrayBuffer.o \
	$(ARCH)/vm/lang/js/native/builtin/Atomics/native_Atomics.o \
	$(ARCH)/vm/lang/js/native/builtin/RegExp/native_RegExp.o \
	$(ARCH)/vm/lang/js/native/builtin/Math/native_Math.o \
	$(ARCH)/vm/lang/js/native/builtin/Date/native_Date.o \
	$(ARCH)/vm/lang/js/native/builtin/JSON/JSON.o \
	$(ARCH)/vm/lang/js/native/builtin/JSON/native_JSON.o \
	$(ARCH)/vm/lang/js/native/builtin/Intl/native_Intl.o \
	\
	$(ARCH)/vm/lang/js/native/natives/natives.o \
	$(ARCH)/vm/lang/js/native/natives/Console/native_Console.o \
	$(ARCH)/vm/lang/js/native/natives/TextEncoder/native_TextEncoder.o \
	$(ARCH)/vm/lang/js/native/natives/Stream/native_Stream.o \
	$(ARCH)/vm/lang/js/native/natives/Process/native_Process.o \
	$(ARCH)/vm/lang/js/native/natives/Buffer/native_Buffer.o \
	$(ARCH)/vm/lang/js/native/natives/URL/native_URL.o \
	$(ARCH)/vm/lang/js/native/natives/EventTarget/native_EventTarget.o \
	$(ARCH)/vm/lang/js/native/natives/AbortController/native_AbortController.o \
	$(ARCH)/vm/lang/js/native/natives/EventEmitter/native_EventEmitter.o \
	$(ARCH)/vm/lang/js/native/natives/Web/native_Web.o

# Browser natives: DOM/event/web/canvas bridges consumed by WidgetWebview.
BROWSER_NATIVE_OBJS = \
	$(ARCH)/natives/js_dom.o \
	$(ARCH)/natives/js_event.o \
	$(ARCH)/natives/js_web.o \
	$(ARCH)/natives/js_canvas.o \
	$(ARCH)/natives/js_glsl.o \
	$(ARCH)/natives/js_glsl_jit_a64.o \
	$(ARCH)/natives/js_webgl.o \
	$(ARCH)/natives/js_wasm.o

TASK_OBJS = $(VM_OBJS) $(NATIVE_OBJS) $(BROWSER_NATIVE_OBJS)

TASK = $(TARGET_DIR)/lib/libmario_jsn.a

# Public headers, installed as <mario/*.h>. js_natives_priv.h stays private.
MARIO_HEADERS = $(MARIO_VM)/mario/mario.h \
	natives/js_dom.h \
	natives/js_event.h \
	natives/js_web.h \
	natives/js_canvas.h \
	natives/js_wasm.h

all: $(TASK)

$(TASK): $(TASK_OBJS)
	@mkdir -p $(TARGET_DIR)/lib
	@mkdir -p $(TARGET_DIR)/include/mario
	$(AR) crs $(TASK) $(TASK_OBJS)
	cp $(MARIO_HEADERS) $(TARGET_DIR)/include/mario/

# The interpreter loop in mario.c is the browser's hottest code, and the
# size-first release flag ($(SIZE_OPT): -Oz/-Os, see host.rule) keeps its
# static-inline helpers out of line, which costs about a third of the run time
# on script-heavy pages. Swap that one flag for a speed level on the VM objects
# only. It is replaced in place, so a later -O in CFLAGS_EXTRA (the ASan build)
# still wins, and DEBUG=yes / OS_TYPE=ewokos builds, which define no SIZE_OPT,
# are untouched. `make VM_OPT=-Oz` restores the size-first build.
VM_OPT ?= -O2
VM_CFLAGS = $(CFLAGS)
ifneq ($(SIZE_OPT),)
VM_CFLAGS = $(patsubst $(SIZE_OPT),$(VM_OPT),$(CFLAGS))
endif

$(ARCH)/vm/%.o: $(MARIO_VM)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(VM_CFLAGS) -c $< -o $@

# The software WebGL stack (GLSL interpreter + fragment rasterizer) is the
# hottest code on canvas/map pages - a fullscreen post pass runs ~1M shader
# evaluations per frame. Give these two objects the same speed-level override
# as the VM core instead of the size-first default (-Oz keeps the interpreter's
# small helpers out of line and roughly doubles per-fragment cost).
$(ARCH)/natives/js_glsl.o: natives/js_glsl.c
	@mkdir -p $(dir $@)
	$(CC) $(VM_CFLAGS) -c $< -o $@
# The aarch64 GLSL JIT reuses the easm instruction emitter; same speed-level
# override as the interpreter (its compile driver is cold, the generated
# code is what runs per fragment).
$(ARCH)/natives/js_glsl_jit_a64.o: natives/js_glsl_jit_a64.c
	@mkdir -p $(dir $@)
	$(CC) $(VM_CFLAGS) -I ../easm/src -c $< -o $@
$(ARCH)/natives/js_webgl.o: natives/js_webgl.c
	@mkdir -p $(dir $@)
	$(CC) $(VM_CFLAGS) -c $< -o $@

-include $(TASK_OBJS:.o=.d)

clean:
	rm -rf $(ARCH)
	rm -f $(TASK)
