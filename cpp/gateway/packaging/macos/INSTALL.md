# Install on Apple Silicon

Run `shasum -a 256 -c SHA256SUMS` next to the archive. Extract the verified archive into a new directory. `VERSION`
records the source commit, toolchain and minimum macOS version. The ARM64 executable is under `bin/`, with
third-party licences under `licenses/`.

From the extracted directory, run `./bin/uos-gateway --version`. It prints `uos-gateway` and the full source commit
recorded in `VERSION`, then exits. The version command works offline.

The packaged Darwin binary also has an owner-local development service entrypoint:

```sh
./bin/uos-gateway --mac-service /absolute/state-root /absolute/extracted-package
```

This serves the ordinary C++ application on `0.0.0.0:7999`, reads
`/absolute/state-root/.data/kv-bun.sqlite3`, and uses the extracted package for static assets. It deliberately
skips the Linux sealed-package and Landlock/seccomp bootstrap because those controls do not exist on Darwin.
Use it only under the owner's login LaunchAgent with a private state root. It is not the Linux production
package and does not carry the Linux confinement receipt. To roll back a Mac file installation, select your
previous extracted directory and check its `VERSION`.
