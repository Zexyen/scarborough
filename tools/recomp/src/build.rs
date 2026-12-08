//! Compiles the lifted shards in <root>/generated into <root>/build/game.so with clang alone: no CMake, no system
//! headers (runtime/freestanding stands in for them) and no C runtime objects. A release folder runs this on the
//! player's PC with the clang it ships in deps/llvm; the prebuilt build/scarborough then loads the game.so.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::thread;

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

    // the release's own clang, or the one on PATH in a source checkout
    let bundled = root.join("deps/llvm/bin/clang++");
    let clang = if bundled.exists() { bundled } else { PathBuf::from("clang++") };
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
                cmd.args(["-std=c++20", "-O1", "-fPIC", "-fno-stack-protector", "-nostdlibinc", "-nostdinc++", "-w", "-c"]);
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

    // linked under another name and renamed, so a cancelled link never leaves a game.so that looks finished
    let part = out_dir.join("game.so.part");
    let ok = Command::new(&clang)
        .args(["-shared", "-nostdlib", "-fuse-ld=lld", "-Wl,-Bsymbolic", "-Wl,-soname,game.so", "-o"])
        .arg(&part)
        .args(srcs.iter().map(|s| obj_of(s)))
        .status()
        .map_err(|e| format!("{}: {}", clang.display(), e))?
        .success();
    if !ok {
        return Err("linking game.so failed".into());
    }
    let out = out_dir.join("game.so");
    fs::rename(&part, &out).map_err(|e| format!("{}: {}", out.display(), e))?;
    println!("[{}/{}] {}", total, total, out.display());
    Ok(())
}
