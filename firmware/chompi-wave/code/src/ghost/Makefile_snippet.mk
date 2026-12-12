# Append to firmware/chompi-wave/code/src/Makefile
C_INCLUDES += -Ighost

CPP_SOURCES += \
	ghost/phrase_gen.cpp \
	ghost/judge_engine.cpp \
	ghost/ghost_state.cpp \
	ghost/sample_slicer.cpp \
	ghost/groove_clock.cpp \
	ghost/loop_recorder.cpp \
	ghost/led_renderer.cpp \
	ghost/score_store.cpp \
	ghost/ghost_app.cpp

CXXFLAGS += -std=c++17 -fno-exceptions -fno-rtti
