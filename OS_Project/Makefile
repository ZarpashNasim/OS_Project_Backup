# # =============================================================================
# # Makefile — Chrono Rift
# # =============================================================================
# # Builds three binaries — arbiter, hip, asp — by globbing *.cpp from each
# # source folder. Output binaries land in ./build/ to avoid a name collision
# # with the source folders (which share the same names).
# #
# # Run the game with:
# #   ./build/arbiter <roll-number> &
# #   ./build/hip                    &
# #   ./build/asp                    &
# #
# # Or use `make run` to launch all three.
# #
# # Library choice (Section 9 — GUI):
# #   * HIP owns the SFML window and the renderer thread, so it links
# #     -lsfml-graphics -lsfml-window -lsfml-system + -lrt.
# #   * Arbiter and ASP have no UI — they only need -lrt for shm_open.
# # =============================================================================

# CXX      = g++
# CXXFLAGS = -Wall -Wextra -std=c++17 -pthread

# # Per-binary library lists.
# LIBS_HIP     = -lsfml-graphics -lsfml-window -lsfml-system -lrt
# LIBS_ARBITER = -lrt
# LIBS_ASP     = -lrt

# BUILD_DIR = build
# TARGETS   = $(BUILD_DIR)/arbiter $(BUILD_DIR)/hip $(BUILD_DIR)/asp

# all: $(BUILD_DIR) $(TARGETS)
# 	@echo Build complete. Binaries are in $(BUILD_DIR)/

# $(BUILD_DIR):
# 	@mkdir -p $(BUILD_DIR)

# $(BUILD_DIR)/arbiter: arbiter/*.cpp arbiter/*.h | $(BUILD_DIR)
# 	$(CXX) $(CXXFLAGS) arbiter/*.cpp -o $@ $(LIBS_ARBITER)

# $(BUILD_DIR)/hip: hip/*.cpp hip/*.h | $(BUILD_DIR)
# 	$(CXX) $(CXXFLAGS) hip/*.cpp -o $@ $(LIBS_HIP)

# $(BUILD_DIR)/asp: asp/*.cpp asp/*.h | $(BUILD_DIR)
# 	$(CXX) $(CXXFLAGS) asp/*.cpp -o $@ $(LIBS_ASP)

# clean:
# 	rm -rf $(BUILD_DIR)

# # Convenience: launch a game using the ROLL_NO env var (default 24000000).
# run: all
# 	@echo "Starting Chrono Rift. Close the SFML window or press Q to quit."
# 	@./$(BUILD_DIR)/asp     > /tmp/asp.log     2>&1 & \
# 	 ./$(BUILD_DIR)/hip     > /tmp/hip.log     2>&1 & \
# 	 ./$(BUILD_DIR)/arbiter $${ROLL_NO:-24000000}

# .PHONY: all clean run


# =============================================================================
# Makefile — Chrono Rift
# =============================================================================
# Builds three binaries — arbiter, hip, asp — by globbing *.cpp from each
# source folder. Output binaries land in ./build/ to avoid a name collision
# with the source folders (which share the same names).
#
# Library choice (Section 9 — GUI):
#   * HIP owns the SFML window and the renderer thread, so it links
#     -lsfml-graphics -lsfml-window -lsfml-system + -lrt.
#   * Arbiter and ASP have no UI — they only need -lrt for shm_open.
#
# Launch options (pick one):
#
#   make                    # build everything (default target)
#
#   make run                # one-terminal launch with party size = 1.
#                           # Pipes "1" into arbiter, then forks hip+asp.
#                           # Best for quick demos.
#
#   make arbiter            # interactive: run ONLY the arbiter in foreground
#                           # so you can pick the party size at the prompt.
#                           # Then in a second shell, run `make subprocs`.
#
#   make subprocs           # launch ONLY hip + asp in the background.
#                           # Use after `make arbiter` finishes its prompt.
#
#   make stop               # kill any leftover game processes and clean
#                           # up the shared memory segment. Use this if
#                           # the game hung or you Ctrl+C'd at an awkward
#                           # moment.
#
# Roll number override:
#   ROLL_NO=24001234 make run
#   ROLL_NO=24001234 make arbiter
# =============================================================================

CXX      = g++
CXXFLAGS = -Wall -Wextra -std=c++17 -pthread

# Per-binary library lists.
LIBS_HIP     = -lsfml-graphics -lsfml-window -lsfml-system -lrt
LIBS_ARBITER = -lrt
LIBS_ASP     = -lrt

BUILD_DIR = build
TARGETS   = $(BUILD_DIR)/arbiter $(BUILD_DIR)/hip $(BUILD_DIR)/asp

# Default roll number when ROLL_NO is not supplied.
ROLL_NO ?= 24000000

# Where to put per-process logs when running detached.
LOG_DIR  = /tmp
SHM_NAME = /dev/shm/chrono_rift_shm

# =============================================================================
# Build targets
# =============================================================================

all: $(BUILD_DIR) $(TARGETS)
	@echo "Build complete. Binaries in $(BUILD_DIR)/"

$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/arbiter: arbiter/*.cpp arbiter/*.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) arbiter/*.cpp -o $@ $(LIBS_ARBITER)

$(BUILD_DIR)/hip: hip/*.cpp hip/*.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) hip/*.cpp -o $@ $(LIBS_HIP)

$(BUILD_DIR)/asp: asp/*.cpp asp/*.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) asp/*.cpp -o $@ $(LIBS_ASP)

clean:
	rm -rf $(BUILD_DIR)

# =============================================================================
# Run targets
# =============================================================================

# `make run` — single-command non-interactive launch with party size = 1.
# The party size is piped into stdin so the arbiter doesn't suspend on
# background read. Logs from hip and asp go to /tmp so they don't clutter
# the terminal. The arbiter itself runs in the foreground.
run: all stop
	@echo "===== Chrono Rift =================================="
	@echo "Roll seed: $(ROLL_NO)   Party size: 1 (auto)"
	@echo "Logs: $(LOG_DIR)/hip.log  $(LOG_DIR)/asp.log"
	@echo "Press Q in the SFML window or close it to quit."
	@echo "===================================================="
	@echo "1" | ./$(BUILD_DIR)/arbiter $(ROLL_NO) & \
	 ARB_PID=$$!; \
	 sleep 1; \
	 ./$(BUILD_DIR)/hip > $(LOG_DIR)/hip.log 2>&1 & \
	 HIP_PID=$$!; \
	 ./$(BUILD_DIR)/asp > $(LOG_DIR)/asp.log 2>&1 & \
	 ASP_PID=$$!; \
	 wait $$ARB_PID; \
	 kill $$HIP_PID $$ASP_PID 2>/dev/null; true

# `make arbiter` — run the arbiter in the foreground so the user can
# answer the party-size prompt. Inside the SAME terminal, blocks until
# the game ends. Run `make subprocs` in a SEPARATE terminal to launch
# HIP and ASP.
arbiter: all stop
	@echo "===== Chrono Rift (arbiter only) ==================="
	@echo "Answer the party-size prompt below."
	@echo "Then, in another shell, run:  make subprocs"
	@echo "Roll seed: $(ROLL_NO)"
	@echo "===================================================="
	@./$(BUILD_DIR)/arbiter $(ROLL_NO)

# `make subprocs` — launch HIP and ASP. Run this in a SECOND shell after
# `make arbiter` is showing "waiting for HIP and ASP to attach...".
subprocs: all
	@echo "Launching HIP and ASP..."
	@echo "Logs: $(LOG_DIR)/hip.log  $(LOG_DIR)/asp.log"
	@./$(BUILD_DIR)/hip > $(LOG_DIR)/hip.log 2>&1 & \
	 ./$(BUILD_DIR)/asp > $(LOG_DIR)/asp.log 2>&1 & \
	 echo "HIP and ASP launched (pids will appear above)."

# `make stop` — kill any leftover game processes and clean up shared memory.
# Useful when a previous run left things in a bad state. Always safe to run
# even when nothing is running. Uses -x (exact match on basename) to avoid
# matching grep, make itself, or anything else that mentions the path.
stop:
	-@pkill -x arbiter 2>/dev/null; true
	-@pkill -x hip     2>/dev/null; true
	-@pkill -x asp     2>/dev/null; true
	-@sleep 1
	-@pkill -9 -x arbiter 2>/dev/null; true
	-@pkill -9 -x hip     2>/dev/null; true
	-@pkill -9 -x asp     2>/dev/null; true
	-@rm -f $(SHM_NAME)
	@true

# `make help` — print a quick reference.
help:
	@echo "Chrono Rift Makefile targets:"
	@echo ""
	@echo "  make            Build all three binaries to ./$(BUILD_DIR)/"
	@echo "  make clean      Remove build artifacts"
	@echo ""
	@echo "  make run        Single-command launch (party size = 1)"
	@echo "  make arbiter    Run arbiter in foreground (interactive prompt)"
	@echo "  make subprocs   Launch HIP and ASP in background (use after"
	@echo "                  'make arbiter' in a separate terminal)"
	@echo "  make stop       Kill any running game processes + clean SHM"
	@echo ""
	@echo "  make help       Print this message"
	@echo ""
	@echo "Override the roll number:"
	@echo "  ROLL_NO=24001234 make run"
	@echo "  ROLL_NO=24001234 make arbiter"

.PHONY: all clean run arbiter subprocs stop help