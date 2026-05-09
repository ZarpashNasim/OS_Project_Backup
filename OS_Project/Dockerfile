# =============================================================================
# Dockerfile — Chrono Rift
# =============================================================================
# This Dockerfile is taken directly from the Chrono Rift Docker Build Setup
# Guide (Section 5). It installs the standard build tools plus all four
# supported UI libraries (SFML / SDL2 / GLFW / ncurses) so any GUI choice
# works out of the box.
#
# Our implementation uses ncurses (Section 9 — TUI). The relevant package
# `libncurses-dev` is already in the apt install list below.
#
# Build the image (one-time, takes 2-5 minutes):
#   docker build -t chrono-rift-env .
#
# Launch a development container with the project mounted at /app:
#   docker run -it --rm -v $(pwd):/app chrono-rift-env
#
# Then inside the container:
#   make
#   ./build/arbiter 24001234 &
#   ./build/hip                &
#   ./build/asp                &
# =============================================================================

FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive

# Install core build tools and all supported GUI libraries.
# Note: fonts-dejavu-core is required for SFML text rendering. Without it,
# our SFML UI in HIP would render with empty placeholders for all text.
RUN apt-get update && apt-get install -y \
    build-essential \
    cmake \
    gdb \
    libsfml-dev \
    libsdl2-dev \
    libglfw3-dev \
    libncurses-dev \
    fonts-dejavu-core \
    && rm -rf /var/lib/apt/lists/*

# Copy and install any extra packages declared in requirements.txt.
COPY requirements.txt /tmp/requirements.txt
RUN grep -v '^#' /tmp/requirements.txt | grep -v '^$' | \
    xargs -r apt-get install -y && rm -rf /var/lib/apt/lists/*

WORKDIR /app

CMD ["bash"]
