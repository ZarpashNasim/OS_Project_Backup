# Chrono Rift — CS 2006 OS Project, Spring 2026

A multi-process tactical RPG demonstrating POSIX shared memory, signals,
unnamed semaphores, deadlock detection, and pthread-based concurrency.

## Quick start (inside the Docker container)

```bash
# Build the Docker image (one-time)
docker build -t chrono-rift-env .

# Linux: enable X11 forwarding for SFML, then enter the container
xhost +local:docker
docker run -it --rm \
    -e DISPLAY=$DISPLAY \
    -v /tmp/.X11-unix:/tmp/.X11-unix \
    -v $(pwd):/app \
    chrono-rift-env

# Inside the container — build all three binaries
make

# Run the game (use your roll number as the seed)
./build/arbiter 24001234 &
./build/hip                &
./build/asp                &
```

The SFML game window will appear. Press the menu keys (1=Strike, 5=Heal,
6=Skip, etc.) and follow up with target selection where applicable.
Press Q or close the window to quit.

## Note on the binary output location

Per the spec's required folder structure, source folders are named
`arbiter/`, `hip/`, and `asp/`. A binary cannot be created at the project
root with the same name as an existing directory (the linker refuses to
overwrite a directory). To resolve this, the Makefile outputs binaries
to `./build/arbiter`, `./build/hip`, `./build/asp`. The `./<name>` invocation
shown in the Docker guide is replaced with `./build/<name>`.

## Folder structure

```
.
├── Dockerfile               # Ubuntu 22.04 + SFML + DejaVu fonts
├── Makefile                 # builds 3 binaries to ./build/
├── requirements.txt         # empty (everything in Dockerfile)
├── arbiter/                 # central authority + scheduler + deadlock
│   ├── arbiter.cpp
│   ├── scheduler.{h,cpp}
│   ├── actions.{h,cpp}
│   ├── artifacts.{h,cpp}
│   ├── inventory.{h,cpp}
│   └── shared.{h,cpp}
├── hip/                     # SFML window + per-player input threads
│   ├── hip.cpp
│   ├── ui_renderer.{h,cpp}
│   └── shared.{h,cpp}
├── asp/                     # NPC threads + SIGUSR1 stun handler
│   ├── asp.cpp
│   └── shared.{h,cpp}
└── report.pdf               # turnaround analysis + screenshots
```

## OS concepts demonstrated

| Section | Mechanism                                        | File(s)            |
|--------:|--------------------------------------------------|--------------------|
| 2       | One pthread per player / NPC                     | hip.cpp, asp.cpp   |
| 3       | Stamina arrival-time scheduling                  | scheduler.cpp      |
| 4       | shared memory (shm_open + mmap), pshared mutexes | shared.{h,cpp}     |
| 5       | SIGUSR1 stun via nanosleep in handler            | hip.cpp, asp.cpp   |
| 6       | First-fit allocator with min-eviction compaction | inventory.{h,cpp}  |
| 7       | Resource table + wait-for-graph deadlock detect  | artifacts.{h,cpp}  |
| 8       | SIGSTOP / SIGCONT / SIGALRM Ultimate window      | arbiter.cpp        |
| 9       | SFML rendering thread reading shared memory      | ui_renderer.{h,cpp}|
| 10      | Roll-seed-driven entity stats, action menu       | actions.cpp, hip.cpp |
