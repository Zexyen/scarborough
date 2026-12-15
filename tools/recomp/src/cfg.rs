#![allow(dead_code)]

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use iced_x86::{Decoder, DecoderOptions, FlowControl, Instruction, Mnemonic, OpKind, Register};
use crate::pe::PeImage;

#[derive(Debug, Clone)]
pub struct JumpTable {
    pub jmp_va: u32,
    pub table_va: u32,
    pub index_reg: Register,
    pub is_reg_indirect: bool,
    pub targets: Vec<u32>,
}

#[derive(Debug)]
pub struct FunctionInfo {
    pub entry_va: u32,
    pub instructions: BTreeMap<u32, Instruction>,
    pub jump_tables: BTreeMap<u32, JumpTable>,
    pub indirect_jmps: Vec<u32>,
    pub tail_calls: BTreeMap<u32, u32>,
}

pub struct AnalysisResult {
    pub functions: BTreeMap<u32, FunctionInfo>,
    pub jump_table_bytes: BTreeSet<u32>,
    pub total_instructions: usize,
    pub mnemonic_counts: BTreeMap<String, usize>,
    pub unresolved_indirect_jmps: Vec<(u32, u32)>,
}

fn is_non_usermode_or_junk(m: Mnemonic) -> bool {
    matches!(
        m,
        Mnemonic::INVALID
            | Mnemonic::In
            | Mnemonic::Out
            | Mnemonic::Insb
            | Mnemonic::Insw
            | Mnemonic::Insd
            | Mnemonic::Outsb
            | Mnemonic::Outsw
            | Mnemonic::Outsd
            | Mnemonic::Arpl
            | Mnemonic::Cli
            | Mnemonic::Sti
            | Mnemonic::Hlt
            | Mnemonic::Iret
            | Mnemonic::Iretd
            | Mnemonic::Retf
            | Mnemonic::Les
            | Mnemonic::Lds
            | Mnemonic::Aaa
            | Mnemonic::Aas
            | Mnemonic::Aam
            | Mnemonic::Aad
            | Mnemonic::Das
            | Mnemonic::Daa
            | Mnemonic::Salc
            | Mnemonic::Int1
            | Mnemonic::Bound
            | Mnemonic::Into
            | Mnemonic::Enter
            | Mnemonic::Fbstp
            | Mnemonic::Fnsave
            | Mnemonic::Frstor
            | Mnemonic::Xlatb
            | Mnemonic::Rdtscp
    )
}

fn is_valid_prologue_byte(pe: &PeImage, va: u32) -> bool {
    let b0 = match pe.read_u8(va) {
        Some(b) => b,
        None => return false,
    };
    if b0 == 0xCC || b0 == 0x00 {
        return false;
    }
    if va == pe.text_va {
        return true;
    }
    let prev = pe.read_u8(va - 1).unwrap_or(0);
    if prev == 0xCC || prev == 0x90 || prev == 0xC3 {
        return true;
    }
    // Preceded by `ret imm16` (c2 xx xx), `jmp rel8` (eb xx), or `jmp rel32` (e9 xx xx xx xx)
    if va >= pe.text_va + 2 && pe.read_u8(va - 2) == Some(0xEB) {
        return true;
    }
    if va >= pe.text_va + 3 && pe.read_u8(va - 3) == Some(0xC2) {
        return true;
    }
    if va >= pe.text_va + 5 && pe.read_u8(va - 5) == Some(0xE9) {
        return true;
    }
    let b1 = pe.read_u8(va + 1).unwrap_or(0);
    let b2 = pe.read_u8(va + 2).unwrap_or(0);
    if b0 == 0x55 && b1 == 0x8B && b2 == 0xEC {
        return true;
    }
    if b0 == 0x8B && b1 == 0xFF && b2 == 0x55 {
        return true;
    }
    if b0 == 0xFF && b1 == 0x25 {
        if let Some(target) = pe.read_u32(va + 2) {
            if pe.iat.contains_key(&target) {
                return true;
            }
        }
    }
    if (b0 == 0x83 || b0 == 0x81) && b1 == 0xEC {
        return true;
    }
    false
}

fn decode_one(pe: &PeImage, va: u32) -> Option<Instruction> {
    if !pe.is_in_text(va) {
        return None;
    }
    let off = pe.va_to_file_offset(va)?;
    let max_len = ((pe.text_end - va) as usize).min(15);
    if max_len == 0 {
        return None;
    }
    let slice = &pe.raw[off..off + max_len];
    let mut decoder = Decoder::with_ip(32, slice, va as u64, DecoderOptions::NONE);
    let instr = decoder.decode();
    if instr.is_invalid() || instr.len() == 0 {
        return None;
    }
    Some(instr)
}

fn looks_like_real_function(pe: &PeImage, start_va: u32) -> bool {
    let mut va = start_va;
    for _ in 0..32 {
        let instr = match decode_one(pe, va) {
            Some(i) => i,
            None => return false,
        };
        if is_non_usermode_or_junk(instr.mnemonic()) {
            return false;
        }
        // Reject segment registers other than FS
        if !matches!(instr.segment_prefix(), Register::None | Register::FS) {
            return false;
        }
        match instr.flow_control() {
            FlowControl::Return | FlowControl::UnconditionalBranch | FlowControl::IndirectBranch => {
                return true;
            }
            FlowControl::ConditionalBranch | FlowControl::Call => {
                let tgt = instr.near_branch32();
                if !pe.is_in_text(tgt) {
                    return false;
                }
                return true;
            }
            FlowControl::Interrupt => return false,
            _ => va = instr.next_ip32(),
        }
    }
    true
}

// The largest switch in the Steam exe has 5245 cases (0x008cc3d4, issue 55)
const MAX_TABLE_ENTRIES: usize = 65536;

fn try_extract_jump_table(
    pe: &PeImage,
    func_va: u32,
    jmp_instr: &Instruction,
    prev_instrs: &[Instruction],
    all_func_entries: &BTreeSet<u32>,
    jump_table_bytes: &mut BTreeSet<u32>,
) -> Option<JumpTable> {
    if jmp_instr.op0_kind() != OpKind::Memory {
        return None;
    }
    let scale = jmp_instr.memory_index_scale();
    let idx_reg = jmp_instr.memory_index();
    let base_reg = jmp_instr.memory_base();
    let disp = jmp_instr.memory_displacement32();

    if base_reg != Register::None || scale != 4 || idx_reg == Register::None {
        return None;
    }
    if pe.iat.contains_key(&disp) {
        return None;
    }
    if pe.va_to_file_offset(disp).is_none() {
        return None;
    }

    let mut max_entries: Option<usize> = None;
    let mut byte_idx_table: Option<u32> = None;
    let mut via_byte_table = false;

    for pi in prev_instrs.iter().rev().take(12) {
        if pi.mnemonic() == Mnemonic::Movzx
            && pi.op0_kind() == OpKind::Register
            && pi.op0_register() == idx_reg
            && pi.op1_kind() == OpKind::Memory
            && pi.memory_index_scale() == 1
        {
            // shortcut: `[reg+disp32]` decodes with reg as the base, so byte_idx_table stays None for
            // it and the table is bounded by the cmp alone. Upgrade if a jump table is ever over-read.
            via_byte_table = true;
            if pi.memory_base() == Register::None {
                byte_idx_table = Some(pi.memory_displacement32());
            }
        }
        // `cmp idx, reg` is this switch's bound and its value is unknown: an older cmp belongs to other code
        if pi.mnemonic() == Mnemonic::Cmp
            && !via_byte_table
            && pi.op0_kind() == OpKind::Register
            && pi.op0_register() == idx_reg
            && pi.op1_kind() == OpKind::Register
        {
            break;
        }
        if pi.mnemonic() == Mnemonic::Cmp
            && matches!(
                pi.op1_kind(),
                OpKind::Immediate8 | OpKind::Immediate8to32 | OpKind::Immediate32
            )
        {
            let imm = pi.immediate32() as usize;
            if imm <= MAX_TABLE_ENTRIES {
                max_entries = Some(imm + 1);
                break;
            }
        }
    }

    let table_cap = if let (Some(bt_va), Some(n)) = (byte_idx_table, max_entries) {
        let mut mx = 0usize;
        for i in 0..n {
            let bva = bt_va.wrapping_add(i as u32);
            if pe.is_in_text(bva) {
                jump_table_bytes.insert(bva);
            }
            if let Some(b) = pe.read_u8(bva) {
                mx = mx.max(b as usize);
            }
        }
        Some(mx + 1)
    } else {
        max_entries
    };

    let limit = table_cap.unwrap_or(512).min(MAX_TABLE_ENTRIES + 1);
    let jmp_va = jmp_instr.ip32();
    let mut targets = Vec::new();

    for i in 0..limit {
        let entry_va = disp.wrapping_add((i * 4) as u32);
        let tgt = match pe.read_u32(entry_va) {
            Some(v) => v,
            None => break,
        };
        if !pe.is_in_text(tgt) {
            break;
        }
        let dist = if tgt >= jmp_va { tgt - jmp_va } else { jmp_va - tgt };
        if dist > 0x40000 {
            break;
        }
        if tgt != func_va && all_func_entries.contains(&tgt) && targets.len() >= 2 && table_cap.is_none() {
            break;
        }
        if let Some(ti) = decode_one(pe, tgt) {
            if ti.mnemonic() == Mnemonic::Int3 || is_non_usermode_or_junk(ti.mnemonic()) {
                break;
            }
        } else {
            break;
        }
        targets.push(tgt);
    }

    // A byte index table can map every case to one target (issue 30: 0x00c38cca)
    if targets.len() >= 2 || (via_byte_table && max_entries.is_some() && !targets.is_empty()) {
        Some(JumpTable {
            jmp_va,
            table_va: disp,
            index_reg: idx_reg,
            is_reg_indirect: false,
            targets,
        })
    } else {
        None
    }
}

pub fn analyze_binary(pe: &PeImage) -> AnalysisResult {
    let mut func_entries: BTreeSet<u32> = BTreeSet::new();

    // 1. Entry point & SafeSEH handlers
    func_entries.insert(pe.entry_point_va);
    for &h in &pe.seh_handlers {
        if pe.is_in_text(h) {
            func_entries.insert(h);
        }
    }

    // 2. Scan .rdata and .data for 4-byte aligned pointers into .text
    for sec in &pe.sections {
        if sec.name == ".rdata" || sec.name == ".data" {
            let start = sec.raw_ptr as usize;
            let end = (start + sec.raw_size as usize).min(pe.raw.len());
            let mut off = start;
            let mut prev_was_text = false;
            while off + 4 <= end {
                let val = u32::from_le_bytes(pe.raw[off..off + 4].try_into().unwrap());
                let next_is_text = if off + 8 <= end {
                    let nv = u32::from_le_bytes(pe.raw[off + 4..off + 8].try_into().unwrap());
                    pe.is_in_text(nv)
                } else {
                    false
                };
                if pe.is_in_text(val) && looks_like_real_function(pe, val) {
                    if prev_was_text || next_is_text || is_valid_prologue_byte(pe, val) {
                        func_entries.insert(val);
                    }
                    prev_was_text = true;
                } else {
                    prev_was_text = false;
                }
                off += 4;
            }
        }
    }

    // Include all IAT jump thunks (`jmp dword ptr [IAT]`)
    let text = pe.text_bytes();
    for i in 0..text.len().saturating_sub(6) {
        if text[i] == 0xFF && text[i + 1] == 0x25 {
            let target = u32::from_le_bytes(text[i + 2..i + 6].try_into().unwrap());
            if pe.iat.contains_key(&target) {
                let va = pe.text_va + i as u32;
                if i == 0
                    || matches!(text[i - 1], 0xCC | 0x90 | 0xC3)
                    || (i >= 6 && text[i - 6] == 0xFF && text[i - 5] == 0x25)
                {
                    func_entries.insert(va);
                }
            }
        }
    }

    let mut discovered_funcs: BTreeMap<u32, FunctionInfo> = BTreeMap::new();
    let mut queue: VecDeque<u32> = func_entries.iter().copied().collect();
    let mut visited_funcs: BTreeSet<u32> = BTreeSet::new();
    let mut jump_table_bytes: BTreeSet<u32> = BTreeSet::new();

    let analyze_one = |entry_va: u32,
                       func_entries: &mut BTreeSet<u32>,
                       queue: &mut VecDeque<u32>,
                       jump_table_bytes: &mut BTreeSet<u32>|
     -> FunctionInfo {
        let mut instructions: BTreeMap<u32, Instruction> = BTreeMap::new();
        let mut jump_tables: BTreeMap<u32, JumpTable> = BTreeMap::new();
        let mut indirect_jmps: Vec<u32> = Vec::new();
        let mut tail_calls: BTreeMap<u32, u32> = BTreeMap::new();
        let mut bb_queue: VecDeque<u32> = VecDeque::new();
        bb_queue.push_back(entry_va);

        while let Some(mut cur_va) = bb_queue.pop_front() {
            let mut bb_history: Vec<Instruction> = Vec::new();
            loop {
                if !pe.is_in_text(cur_va) || instructions.contains_key(&cur_va) {
                    break;
                }
                let instr = match decode_one(pe, cur_va) {
                    Some(i) => i,
                    None => break,
                };
                if instr.mnemonic() == Mnemonic::Int3 && cur_va != entry_va {
                    break;
                }
                let next_va = instr.next_ip32();
                instructions.insert(cur_va, instr);
                bb_history.push(instr);

                // Harvest immediate code pointers (callbacks, WndProc, thread entries, atexit)
                if matches!(instr.mnemonic(), Mnemonic::Push | Mnemonic::Mov) {
                    for opi in 0..instr.op_count() {
                        if instr.op_kind(opi) == OpKind::Immediate32 {
                            let imm = instr.immediate32();
                            if pe.is_in_text(imm)
                                && !func_entries.contains(&imm)
                                && ((imm & 0xF) == 0 || is_valid_prologue_byte(pe, imm))
                                && looks_like_real_function(pe, imm)
                            {
                                func_entries.insert(imm);
                                queue.push_back(imm);
                            }
                        }
                    }
                }

                match instr.flow_control() {
                    FlowControl::Next => {
                        cur_va = next_va;
                    }
                    FlowControl::Call => {
                        let target = instr.near_branch32();
                        if target == next_va {
                            cur_va = next_va;
                        } else {
                            if pe.is_in_text(target) && !func_entries.contains(&target) {
                                func_entries.insert(target);
                                queue.push_back(target);
                            }
                            cur_va = next_va;
                        }
                    }
                    FlowControl::IndirectCall => {
                        cur_va = next_va;
                    }
                    FlowControl::Return | FlowControl::Exception => {
                        break;
                    }
                    FlowControl::ConditionalBranch => {
                        let target = instr.near_branch32();
                        if pe.is_in_text(target) && !instructions.contains_key(&target) {
                            bb_queue.push_back(target);
                        }
                        cur_va = next_va;
                    }
                    FlowControl::UnconditionalBranch => {
                        let target = instr.near_branch32();
                        if pe.is_in_text(target) {
                            if target != entry_va && func_entries.contains(&target) {
                                tail_calls.insert(cur_va, target);
                            } else if target != entry_va
                                && target < entry_va
                                && is_valid_prologue_byte(pe, target)
                                && (entry_va - target) > 0x2000
                            {
                                func_entries.insert(target);
                                queue.push_back(target);
                                tail_calls.insert(cur_va, target);
                            } else if !instructions.contains_key(&target) {
                                bb_queue.push_back(target);
                            }
                        }
                        break;
                    }
                    FlowControl::IndirectBranch => {
                        let is_iat_jmp = instr.op0_kind() == OpKind::Memory
                            && instr.memory_base() == Register::None
                            && instr.memory_index() == Register::None
                            && pe.iat.contains_key(&instr.memory_displacement32());
                        if !is_iat_jmp {
                            if let Some(jt) = try_extract_jump_table(
                                pe,
                                entry_va,
                                &instr,
                                &bb_history,
                                func_entries,
                                jump_table_bytes,
                            ) {
                                for i in 0..jt.targets.len() {
                                    let bva = jt.table_va + (i * 4) as u32;
                                    if pe.is_in_text(bva) {
                                        for k in 0..4 {
                                            jump_table_bytes.insert(bva + k);
                                        }
                                    }
                                }
                                for &t in &jt.targets {
                                    if !instructions.contains_key(&t) {
                                        bb_queue.push_back(t);
                                    }
                                }
                                jump_tables.insert(cur_va, jt);
                            } else {
                                indirect_jmps.push(cur_va);
                            }
                        }
                        break;
                    }
                    FlowControl::Interrupt => {
                        if instr.mnemonic() == Mnemonic::Int3 {
                            break;
                        }
                        cur_va = next_va;
                    }
                    _ => {
                        cur_va = next_va;
                    }
                }
            }
        }

        FunctionInfo {
            entry_va,
            instructions,
            jump_tables,
            indirect_jmps,
            tail_calls,
        }
    };

    while let Some(entry_va) = queue.pop_front() {
        if !visited_funcs.insert(entry_va) {
            continue;
        }
        let fi = analyze_one(entry_va, &mut func_entries, &mut queue, &mut jump_table_bytes);
        discovered_funcs.insert(entry_va, fi);
    }

    // Gap sweep with strict validation so embedded tables/data aren't misidentified as code
    let mut covered: Vec<bool> = vec![false; (pe.text_end - pe.text_va) as usize];
    for fi in discovered_funcs.values() {
        for (&va, instr) in &fi.instructions {
            let off = (va - pe.text_va) as usize;
            for k in 0..instr.len() {
                if off + k < covered.len() {
                    covered[off + k] = true;
                }
            }
        }
    }
    for &bva in &jump_table_bytes {
        if pe.is_in_text(bva) {
            covered[(bva - pe.text_va) as usize] = true;
        }
    }

    let mut sweep_found = 0usize;
    let mut idx = 0usize;
    while idx < covered.len() {
        if covered[idx] || text[idx] == 0xCC || text[idx] == 0x90 || text[idx] == 0x00 {
            idx += 1;
            continue;
        }
        let va = pe.text_va + idx as u32;
        let preceded_by_pad = idx == 0
            || text[idx - 1] == 0xCC
            || text[idx - 1] == 0x90
            || jump_table_bytes.contains(&(va - 1));
        if preceded_by_pad && (va & 0xF) == 0 && !visited_funcs.contains(&va) && looks_like_real_function(pe, va) {
            func_entries.insert(va);
            queue.push_back(va);
            sweep_found += 1;
            while let Some(ev) = queue.pop_front() {
                if !visited_funcs.insert(ev) {
                    continue;
                }
                let fi = analyze_one(ev, &mut func_entries, &mut queue, &mut jump_table_bytes);
                for (&iva, ii) in &fi.instructions {
                    let o = (iva - pe.text_va) as usize;
                    for k in 0..ii.len() {
                        if o + k < covered.len() {
                            covered[o + k] = true;
                        }
                    }
                }
                discovered_funcs.insert(ev, fi);
            }
        }
        idx += 1;
    }
    eprintln!("Gap sweep discovered {} additional functions", sweep_found);

    // Filter out any bogus functions containing non-usermode instructions
    let bad_funcs: Vec<u32> = discovered_funcs
        .iter()
        .filter(|(_, fi)| fi.instructions.values().any(|i| is_non_usermode_or_junk(i.mnemonic())))
        .map(|(&va, _)| va)
        .collect();
    if !bad_funcs.is_empty() {
        eprintln!("Filtered {} data-as-code false positive entries", bad_funcs.len());
        for va in bad_funcs {
            discovered_funcs.remove(&va);
        }
    }

    let mut total_instructions = 0usize;
    let mut mnemonic_counts: BTreeMap<String, usize> = BTreeMap::new();
    let mut unresolved_indirect_jmps = Vec::new();

    for (&fva, fi) in &discovered_funcs {
        total_instructions += fi.instructions.len();
        for instr in fi.instructions.values() {
            let m = format!("{:?}", instr.mnemonic());
            *mnemonic_counts.entry(m).or_insert(0) += 1;
        }
        for &jva in &fi.indirect_jmps {
            unresolved_indirect_jmps.push((fva, jva));
        }
    }

    AnalysisResult {
        functions: discovered_funcs,
        jump_table_bytes,
        total_instructions,
        mnemonic_counts,
        unresolved_indirect_jmps,
    }
}
