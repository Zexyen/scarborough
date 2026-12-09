//! Compiles the lifted shards in <root>/generated into <root>/build/game.so (Windows: game.dll) with clang alone: no
//! CMake, no system headers (runtime/freestanding stands in for them) and no C runtime objects. A release folder runs
//! this on the player's PC with the clang it ships in deps/llvm; the prebuilt build/scarborough then loads the game.
//!
//! Windows: game.dll gets runtime/src/game_dll.cpp too (carried in this program, as a release folder has no
//! runtime/src): its entry point and the calls into scarborough.exe, which a DLL cannot import. It imports the few C
//! functions the lifted code calls (sin, floor, ...) from the UCRT, part of Windows 10 and 11, through mingw-w64's
//! import library, and links clang's own helpers (the stack probe) from compiler-rt; the release ships both in deps/llvm.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::thread;

const WINDOWS: bool = cfg!(windows);
/// the target game.dll is compiled for: MinGW's, as scarborough.exe is built with llvm-mingw (release.yml). The bundled
/// clang.exe is LLVM's own Windows build, which would otherwise target MSVC
const WINDOWS_TARGET: &str = "--target=x86_64-w64-windows-gnu";
const GAME_DLL_SRC: &str = include_str!("../../../runtime/src/game_dll.cpp");

pub fn compile_game(root: &Path) -> Result<(), String> {
    let gen = root.join("generated");
    let obj_dir = gen.join("obj");
    let out_dir = root.join("build");
    for d in [&obj_dir, &out_dir] {
        fs::create_dir_all(d).map_err(|e| format!("{}: {}", d.display(), e))?;
    }
    let mut srcs: Vec<PathBuf> = fs::read_dir(&gen)
        .map_err(|e| format!("{}: {}", gen.display(), e))?
        .filter_map(|e| e.ok().map(|e| e.path()))
        .filter(|p| p.extension().is_some_and(|x| x == "cpp"))
        .collect();
    srcs.sort();
    if srcs.is_empty() {
        return Err(format!("no .cpp files in {}", gen.display()));
    }
    if WINDOWS {
        let shim = obj_dir.join("game_dll.cpp");
        fs::write(&shim, GAME_DLL_SRC).map_err(|e| format!("{}: {}", shim.display(), e))?;
        srcs.push(shim);
    }

    // the release's own clang, or the one on PATH in a source checkout
    let bundled = root.join(if WINDOWS { "deps/llvm/bin/clang.exe" } else { "deps/llvm/bin/clang++" });
    let clang = if bundled.exists() { bundled } else { PathBuf::from(if WINDOWS { "clang" } else { "clang++" }) };
    let obj_of = |src: &Path| obj_dir.join(src.file_stem().unwrap()).with_extension("o");

    let total = srcs.len() + 1;
    let (next, done, failed) = (AtomicUsize::new(0), AtomicUsize::new(0), AtomicBool::new(false));
    let jobs = thread::available_parallelism().map_or(4, |n| n.get());
    thread::scope(|s| {
        for _ in 0..jobs {
            s.spawn(|| loop {
                let i = next.fetch_add(1, Ordering::SeqCst);
                if i >= srcs.len() || failed.load(Ordering::SeqCst) {
                    return;
                }
                let mut cmd = Command::new(&clang);
                // -nostdlibinc keeps clang's own headers; no -ffreestanding, which would stop memcpy and sqrt
                // from being treated as builtins
                cmd.args(["-std=c++20", "-O1", "-fno-stack-protector", "-nostdlibinc", "-nostdinc++", "-w", "-c"]);
                cmd.arg(if WINDOWS { WINDOWS_TARGET } else { "-fPIC" });
                if cfg!(target_arch = "aarch64") {
                    // the lifted lock-prefixed instructions are __atomic builtins, which aarch64 clang turns into calls
                    // to libgcc's __aarch64_* helpers by default. game.so links without libgcc (-nostdlib), so inline them
                    cmd.arg("-mno-outline-atomics");
                }
                let ok = cmd
                    .arg("-I").arg(root.join("runtime/freestanding"))
                    .arg("-I").arg(root.join("runtime/include"))
                    .arg("-I").arg(&gen)
                    .arg(&srcs[i])
                    .arg("-o").arg(obj_of(&srcs[i]))
                    .status()
                    .map_err(|e| eprintln!("{}: {}", clang.display(), e))
                    .is_ok_and(|st| st.success());
                if !ok {
                    failed.store(true, Ordering::SeqCst);
                    return;
                }
                let n = done.fetch_add(1, Ordering::SeqCst) + 1;
                println!("[{}/{}] {}", n, total, srcs[i].file_name().unwrap().to_string_lossy());
            });
        }
    });
    if failed.load(Ordering::SeqCst) {
        return Err("compiling the lifted code failed".into());
    }

    // linked under another name and renamed, so a cancelled link never leaves a game that looks finished
    let name = if WINDOWS { "game.dll" } else { "game.so" };
    let part = out_dir.join(format!("{}.part", name));
    let mut link = Command::new(&clang);
    link.args(["-shared", "-nostdlib", "-fuse-ld=lld"]);
    if WINDOWS {
        link.arg(WINDOWS_TARGET);
    } else {
        link.args(["-Wl,-Bsymbolic", "-Wl,-soname,game.so"]);
    }
    link.arg("-o").arg(&part).args(srcs.iter().map(|s| obj_of(s)));
    if WINDOWS {
        // the release's UCRT import library, or the one a MinGW clang on PATH finds itself
        let ucrt = root.join("deps/llvm/lib/libucrtbase.a");
        if ucrt.exists() {
            link.arg(ucrt);
        } else {
            link.arg("-lucrtbase");
        }
        if let Some(rt) = compiler_rt(&clang) {
            link.arg(rt);
        }
    }
    let ok = link.status().map_err(|e| format!("{}: {}", clang.display(), e))?.success();
    if !ok {
        return Err(format!("linking {} failed", name));
    }
    let out = out_dir.join(name);
    fs::rename(&part, &out).map_err(|e| format!("{}: {}", out.display(), e))?;
    println!("[{}/{}] {}", total, total, out.display());
    Ok(())
}

/// compiler-rt's builtins for the Windows target (the stack probe large frames call), where clang keeps them; None if it
/// has none there, and the link says what is missing
fn compiler_rt(clang: &Path) -> Option<PathBuf> {
    let out = Command::new(clang)
        .args([WINDOWS_TARGET, "-rtlib=compiler-rt", "-print-libgcc-file-name"])
        .output()
        .ok()?;
    let path = PathBuf::from(String::from_utf8_lossy(&out.stdout).trim());
    path.is_file().then_some(path)
}
