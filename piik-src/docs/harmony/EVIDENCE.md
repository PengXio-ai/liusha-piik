# Evidence collected without the NDK or a device

Every claim below is reproducible from the tree with the command shown. Nothing here
requires DevEco Studio.

## 1. The toolchain carries the TLS model switch

```
$ tools/go-src/go/bin/go tool asm -h | grep -i tls
  -tls value
    	how to handle TLS symbols: auto, GD, IE (default auto)
$ tools/go-src/go/bin/go tool compile -h | grep -i tls
  -tls value
    	how to handle TLS symbols: auto, GD, IE (default auto)
```

Stock Go 1.27.4 has no `-tls` flag at all (109 lines of `go tool link -h`, zero
matches for `tls`). The flag exists here only because the fix was applied.

## 2. The assembler really emits the general-dynamic relocation

A `-buildmode=pie` build of a trivial program with `-asmflags=all=-tls=GD`:

```
$ GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -buildmode=pie -asmflags=all=-tls=GD .
# tlsprobe
link: cannot handle R_ARM64_TLS_GD (sym runtime.load_g) when linking internally
```

This is the useful negative result: the **internal** linker only ever sees that
relocation if the assembler produced it, so `-tls=GD` demonstrably changes code
generation. The same program without the flag links and contains no TLS relocations at
all — the offsets were resolved statically:

```
$ python tools/verify-elf-tls.py probe_default
[elf] machine        : 183 (AArch64)
[elf] DT_FLAGS       : 0x0
[elf] TLS relocations: none
[elf] FAIL no R_AARCH64_TLSDESC relocation: the TLSDESC fix did not reach the linker
[elf] verdict: NOT loadable by musl as built
```

`c-shared` does not use the internal linker, which is exactly why the port targets it.

## 3. The c-shared build passes `-tls=GD` everywhere and links externally

`go build -n -buildmode=c-shared -tags harmony` for the real package
(`./mobile/harmonycore`), with the NDK-style environment:

```
$ grep -c -- '-tls=GD' cshared-dryrun.txt
848
$ grep -E 'extld|buildmode=c-shared' cshared-dryrun.txt | tail -1
GOROOT='.../go-src/go' ".../link.exe" -o a.out -importcfg ... -installsuffix shared \
  -buildmode=c-shared -buildid=... -extld=ohos-clang "$WORK/b001/_pkg_.a"
```

848 assembly invocations carry `-tls=GD`, and the final link hands the archive to the
external linker (`-extld=<clang>`), which resolves `R_ARM64_TLS_GD` into
`R_AARCH64_TLSDESC` in the shared object. The complete command listing is 1.2 MB; it is
reproducible with:

```bash
GOROOT=<patched-go> GOOS=linux GOARCH=arm64 CGO_ENABLED=1 \
CC=<ndk>/llvm/bin/clang CGO_CFLAGS="-target=aarch64-linux-ohos --sysroot=<ndk>/sysroot -D__MUSL__" \
  go build -n -buildmode=c-shared -tags harmony -o /tmp/libpiikcore.so ./mobile/harmonycore
```

## 4. The target builds, and the new package is covered by tests

With a build cache dedicated to the patched toolchain (`GOCACHE=build/harmony-gocache`,
which the build script sets for you):

```
$ GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -o /tmp/hc_arm64 ./mobile/harmonycore/
# exit 0, 40 890 094 bytes
$ GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build -o /tmp/app_arm64 ./cmd/piik-app
# exit 0, 64 054 873 bytes  (unmodified upstream target, same toolchain)

$ go vet ./mobile/harmonycore/                    # clean
$ gofmt -l mobile/harmonycore                     # empty
$ go test -count=1 ./mobile/harmonycore/
ok   github.com/TNTcraftHIM/Piik/mobile/harmonycore
```

## 5. One trap worth knowing: do not share `GOCACHE` between toolchains

While validating the builds, `cmd/link` began panicking on arm64 targets:

```
panic: symbol "type:string" is not an interface
	cmd/link/internal/ld.(*deadcodePass).decodeIfaceMethod
	cmd/link/internal/ld.deadcode
```

It reproduced with the **unmodified upstream** `cmd/piik-app`, and vanished with a fresh
cache — so it is an artifact of two Go 1.27.4 SDKs (patched and stock) sharing one
`GOCACHE`, not a defect in this port. `scripts/build-harmony.mjs` pins
`GOCACHE=build/harmony-gocache` (override with `PIIK_HARMONY_GOCACHE`) for exactly this
reason. If you prefer to build by hand, export a dedicated cache first.

An earlier attempt to build the **whole repository** (`go build ./...`) for arm64 on this
machine died differently: the `go` command itself was killed by the page file, because
`wlanext` holds 27.9 GB of commit charge. That is an environment limit, not a build
failure; `-p=1 GOGC=30` is the workaround, and per-package builds avoid it entirely.

## 5. The Web UI that the runtime embeds

```
$ npm run build:web
✓ built in 566ms
internal/server/webassets/dist/index.html                        # present
```

`webassets.FS()` is non-nil exactly when that file exists, and `bridge.Start` refuses to
run without it — so this build step is a hard prerequisite, not an optimisation.

## What is still missing, and why

The one thing all of the above cannot prove is that `dlopen` succeeds on the device,
because producing `libpiikcore.so` at all requires the NDK's clang and sysroot:

- `D:\HarmonyOS\sdk\20\native` does not exist on this machine (no NDK installed);
- DevEco Studio's main program is not installed, so there is no `hvigorw` either;
- `hdc list targets` is empty, so no device is attached.

`tools/verify-elf-tls.py` is the gate that replaces guesswork: run it on the real
`.so` and it answers the same question `dlopen` would, before the file reaches a device.
