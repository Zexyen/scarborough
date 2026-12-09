mod build;
mod cfg;
mod lifter;
mod pe;

use std::env;
use std::fs;
use std::path::Path;
use std::time::Instant;

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        eprintln!("Usage:");
        eprintln!("  {} analyze <path/to/Bayonetta.exe>", args[0]);
        eprintln!("  {} lift <path/to/Bayonetta.exe> <out_dir> [num_shards]", args[0]);
        eprintln!("  {} compile <root>    (<root>/generated -> <root>/build/game.so, Windows: game.dll)", args[0]);
        std::process::exit(1);
    }

    let cmd = &args[1];
    if cmd == "compile" {
        if let Err(e) = build::compile_game(Path::new(&args[2])) {
            eprintln!("Compile failed: {}", e);
            std::process::exit(1);
        }
        return;
    }
    let exe_path = Path::new(&args[2]);
    let t0 = Instant::now();
    let raw = fs::read(exe_path).unwrap_or_else(|e| {
        eprintln!("Failed to read {}: {}", exe_path.display(), e);
        std::process::exit(1);
    });
    let pe = pe::PeImage::parse(raw).unwrap_or_else(|e| {
        eprintln!("Failed to parse PE: {}", e);
        std::process::exit(1);
    });

    println!(
        "Loaded PE: ImageBase=0x{:08x}, SizeOfImage=0x{:08x}, EntryPoint=0x{:08x}",
        pe.image_base, pe.size_of_image, pe.entry_point_va
    );
    println!(
        "  .text: 0x{:08x}..0x{:08x} ({} bytes), {} IAT imports, {} SafeSEH handlers",
        pe.text_va,
        pe.text_end,
        pe.text_end - pe.text_va,
        pe.iat.len(),
        pe.seh_handlers.len()
    );

    let analysis = cfg::analyze_binary(&pe);
    let elapsed = t0.elapsed();

    let total_jts: usize = analysis.functions.values().map(|f| f.jump_tables.len()).sum();
    println!(
        "Analysis complete in {:.2?}: {} functions, {} instructions, {} jump tables, {} unique mnemonics",
        elapsed,
        analysis.functions.len(),
        analysis.total_instructions,
        total_jts,
        analysis.mnemonic_counts.len()
    );

    match cmd.as_str() {
        "analyze" => {
            let mut sorted: Vec<(&String, &usize)> = analysis.mnemonic_counts.iter().collect();
            sorted.sort_by(|a, b| b.1.cmp(a.1));
            println!("\n=== MNEMONIC CENSUS ({} unique) ===", sorted.len());
            for (m, c) in &sorted {
                println!("  {:24} {:>10}", m, c);
            }
        }
        "lift" => {
            if args.len() < 4 {
                eprintln!("Missing <out_dir> argument");
                std::process::exit(1);
            }
            let out_dir = Path::new(&args[3]);
            let shards: usize = args.get(4).and_then(|s| s.parse().ok()).unwrap_or(128);
            let t1 = Instant::now();
            lifter::lift_all(&pe, &analysis, out_dir, shards).unwrap_or_else(|e| {
                eprintln!("Lift failed: {}", e);
                std::process::exit(1);
            });
            println!(
                "Lifted {} functions into {} shards at {} in {:.2?}",
                analysis.functions.len(),
                shards,
                out_dir.display(),
                t1.elapsed()
            );
        }
        _ => {
            eprintln!("Unknown command '{}'", cmd);
            std::process::exit(1);
        }
    }
}
