# Compiler profile

`driver.profdata` tells clang which parts of the driver run often. `build.sh` uses it, `build-linux.sh` uses `linux/driver.profdata`, and `PGO=off` ignores both. The files hold names of driver functions and branch counts, nothing of the applications. Functions changed since a profile was made are compiled without it, so a new one is only worth making after large changes to command recording.

To make one for Android:

1. Build with `PGO=generate BUILD_DIR=build-pgo ./build.sh <ndk>`. This driver is slow.
2. Run a game with it. Once it is past loading, `setprop debug.mesa.panvk.g2.pgo reset`; some minutes later, `setprop debug.mesa.panvk.g2.pgo write:<file the app may write>`.
3. Merge with the NDK's `llvm-profdata merge -sparse -weighted-input=8,<playing> -weighted-input=1,<loading> -o driver.profdata`. Without the weights the shader compiler, which only runs while loading, has most of the counts. A game that compiles shaders in the background while playing has the same problem: pass `--function=` to keep only the Vulkan and command stream functions of the playing profile, and give it a higher weight (100 was used here).

The static functions of the GPU architectures have the same names and different hashes. A profile made on one architecture has records full of zeros for the others, and clang takes those functions for cold. Convert the result with `merge -text`, remove the records with only zeros, and convert it back.

The functions of the shader compiler have the same hashes on Android and Linux. When only the compiler changed, its counts can come from a `PGO=generate` Linux build that compiles a set of captured shaders on the host. Scale them to the counts of the unchanged compiler functions, and replace only the records of the changed ones.

For Linux, build with `PGO=generate BUILD_DIR=build-linux-pgo ./build-linux.sh <ndk>`, run a game with `LLVM_PROFILE_FILE` set to the output file, and merge the same way into `linux/driver.profdata`. The file is written when the program exits.
