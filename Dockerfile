FROM ubuntu:24.04

ARG USER=defaultuser
# Allow callers to use their host UID when writing to a bind mount.
RUN useradd -m "${USER}" && chmod a+x "/home/${USER}"
# Environment variables
ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y sudo

# Update packages and install basic tools
RUN apt-get update && apt-get install -y \
    openssh-server \
    zsh \
    libspdlog-dev \
    build-essential \
    cmake \
    git \
    curl \
    wget \
    gnupg2 \
    libtbb-dev \
    libeigen3-dev \
    nlohmann-json3-dev \
    python3-dev \
    python3-pip \
    python3-venv \
    python3-numpy \
    python3-matplotlib \
    python3-pandas \
    python3-networkx \
    python3-scipy \
    python3-pil \
    pipx \
    ffmpeg \
    ccache

# Node.js 22 for the web frontend (Vite requires >= 20.19 or >= 22.12; the
# Ubuntu 24.04 nodejs package is 18.x and cannot build the frontend).
RUN curl -fsSL https://deb.nodesource.com/setup_22.x | bash - && \
    apt-get install -y nodejs && \
    rm -rf /var/lib/apt/lists/*

ENV PIPX_HOME=/home/${USER}/.pipx \
    PIPX_BIN_DIR=/home/${USER}/.pipx/bin \
    PIPX_LOG_DIR=/home/${USER}/.pipx/logs \
    MPLCONFIGDIR=/tmp/matplotlib \
    PATH=/home/${USER}/.pipx/bin:${PATH}

COPY --chown=${USER}:${USER} . /home/${USER}/CellEvoX

# Switch to default user
USER ${USER}

# Set the working directory to the repository
WORKDIR /home/${USER}/CellEvoX

RUN python3 -m venv --system-site-packages .venv && \
    .venv/bin/python -m pip install --no-cache-dir -r CellEvoX/scripts/requirements-visualization.txt

# Configure fetches Catch2. Build only the simulator target.
RUN cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release \
        -DCELLEVOX_NATIVE_OPTIMIZATIONS=OFF \
        -DPython3_EXECUTABLE="$PWD/.venv/bin/python" && \
    cmake --build build --target CellEvoX --parallel 2

ENV PATH="/home/${USER}/CellEvoX/build/bin:${PATH}"
