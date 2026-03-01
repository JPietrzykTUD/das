FROM ubuntu:25.04

RUN apt-get update -y && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y \
    build-essential sudo gdb \
    cmake \
    git \
    wget \
    curl \
    unzip \
    vim \
    python3.13 \
    python3-pip \
    python3.13-venv \
    gcc-15 g++-15 \
    clang-20 \
    ninja-build \
    libssl-dev \
    libboost-all-dev \
    libcurl4-gnutls-dev \
    libspdlog-dev \
    doxygen doxygen-doc doxygen-gui graphviz \
    pkg-config uuid-dev libjson-c-dev just && \
    python3 -m venv /opt/venv && \
    /opt/venv/bin/pip install --upgrade pip && \
    sudo update-alternatives --install /usr/bin/clang clang $(which clang-20) 100 && \
    sudo update-alternatives --install /usr/bin/clang++ clang++ $(which clang++-20) 100 && \
    sudo update-alternatives --install /usr/bin/gcc gcc $(which gcc-15) 100 && \
    sudo update-alternatives --install /usr/bin/g++ g++ $(which g++-15) 100 && \
    apt-get clean && rm -rf /var/lib/apt/lists/*

# install uv for easy python dependency management
RUN curl -LsSf https://astral.sh/uv/install.sh | sh

RUN /opt/venv/bin/pip install --no-cache-dir jupyterlab numpy pandas seaborn plotly scipy ipywidgets anywidget widgetsnbextension notebook

ENV PATH="/opt/venv/bin:$PATH"

WORKDIR /DAS
