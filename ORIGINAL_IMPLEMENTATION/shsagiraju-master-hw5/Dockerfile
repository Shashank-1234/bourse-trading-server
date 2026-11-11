# Use Ubuntu 22.04 as the base image
# We specify the platform as linux/amd64 to match the user's request
# and ensure compatibility with the provided pre-compiled libraries.
FROM --platform=linux/amd64 ubuntu:22.04

# Avoid interactive prompts during package installation
ENV DEBIAN_FRONTEND=noninteractive

# Update package lists and install necessary dependencies
# build-essential: includes gcc, make, etc.
# libcriterion-dev: for unit testing
# valgrind: for memory debugging
# gdb: for debugging
# git: for version control
# pkg-config: often needed for library configuration
# binutils: for nm and other binary tools
RUN apt-get update && apt-get install -y \
    build-essential \
    libcriterion-dev \
    valgrind \
    gdb \
    git \
    pkg-config \
    binutils \
    && rm -rf /var/lib/apt/lists/*

# Set the working directory inside the container
WORKDIR /app

# Default command to keep the container running (optional)
# or simply allow the user to specify commands
CMD ["/bin/bash"]
