use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as FmtWrite;
use std::fs;
use std::path::Path;
use iced_x86::{Instruction, MemorySize, Mnemonic, OpKind, Register};

use crate::cfg::{AnalysisResult, FunctionInfo};
use crate::pe::PeImage;

fn is_xmm(r: Register) -> bool {
    matches!(
        r,
        Register::XMM0
            | Register::XMM1
            | Register::XMM2
            | Register::XMM3
            | Register::XMM4
            | Register::XMM5
            | Register::XMM6
            | Register::XMM7
    )
}

fn xmm_idx(r: Register) -> usize {
    match r {
        Register::XMM0 => 0,
        Register::XMM1 => 1,
        Register::XMM2 => 2,
        Register::XMM3 => 3,
        Register::XMM4 => 4,
        Register::XMM5 => 5,
        Register::XMM6 => 6,
        Register::XMM7 => 7,
        _ => 0,
    }
}

fn is_mm(r: Register) -> bool {
    matches!(
        r,
        Register::MM0
            | Register::MM1
            | Register::MM2
            | Register::MM3
            | Register::MM4
            | Register::MM5
            | Register::MM6
            | Register::MM7
    )
}

fn mm_idx(r: Register) -> usize {
    match r {
        Register::MM0 => 0,
        Register::MM1 => 1,
        Register::MM2 => 2,
        Register::MM3 => 3,
        Register::MM4 => 4,
        Register::MM5 => 5,
        Register::MM6 => 6,
        Register::MM7 => 7,
        _ => 0,
    }
}

fn st_idx(r: Register) -> usize {
    match r {
        Register::ST0 => 0,
        Register::ST1 => 1,
        Register::ST2 => 2,
        Register::ST3 => 3,
        Register::ST4 => 4,
        Register::ST5 => 5,
        Register::ST6 => 6,
        Register::ST7 => 7,
        _ => 0,
    }
}

fn reg_size_bits(r: Register) -> u32 {
    match r {
        Register::AL | Register::CL | Register::DL | Register::BL
        | Register::AH | Register::CH | Register::DH | Register::BH => 8,
        Register::AX | Register::CX | Register::DX | Register::BX
        | Register::SP | Register::BP | Register::SI | Register::DI => 16,
        Register::EAX | Register::ECX | Register::EDX | Register::EBX
        | Register::ESP | Register::EBP | Register::ESI | Register::EDI => 32,
        Register::MM0 | Register::MM1 | Register::MM2 | Register::MM3
        | Register::MM4 | Register::MM5 | Register::MM6 | Register::MM7 => 64,
        Register::XMM0 | Register::XMM1 | Register::XMM2 | Register::XMM3
        | Register::XMM4 | Register::XMM5 | Register::XMM6 | Register::XMM7 => 128,
        _ => 32,
    }
}

fn mem_size_bits(ms: MemorySize) -> u32 {
    match ms {
        MemorySize::UInt8 | MemorySize::Int8 => 8,
        MemorySize::UInt16 | MemorySize::Int16 | MemorySize::Float16 => 16,
        MemorySize::UInt32 | MemorySize::Int32 | MemorySize::Float32 => 32,
        MemorySize::UInt64 | MemorySize::Int64 | MemorySize::Float64 | MemorySize::Packed64_UInt8
        | MemorySize::Packed64_Int8 | MemorySize::Packed64_UInt16 | MemorySize::Packed64_Int16
        | MemorySize::Packed64_UInt32 | MemorySize::Packed64_Int32 | MemorySize::Packed64_Float32 => 64,
        MemorySize::UInt128 | MemorySize::Int128 | MemorySize::Packed128_UInt8
        | MemorySize::Packed128_Int8 | MemorySize::Packed128_UInt16 | MemorySize::Packed128_Int16
        | MemorySize::Packed128_UInt32 | MemorySize::Packed128_Int32 | MemorySize::Packed128_UInt64
        | MemorySize::Packed128_Int64 | MemorySize::Packed128_Float32 | MemorySize::Packed128_Float64 => 128,
        MemorySize::Float80 => 80,
        _ => 32,
    }
}

fn reg_read(r: Register) -> String {
    match r {
        Register::EAX => "ctx->eax".into(),
        Register::ECX => "ctx->ecx".into(),
        Register::EDX => "ctx->edx".into(),
        Register::EBX => "ctx->ebx".into(),
        Register::ESP => "ctx->esp".into(),
        Register::EBP => "ctx->ebp".into(),
        Register::ESI => "ctx->esi".into(),
        Register::EDI => "ctx->edi".into(),
        Register::AX => "get_lo16(ctx->eax)".into(),
        Register::CX => "get_lo16(ctx->ecx)".into(),
        Register::DX => "get_lo16(ctx->edx)".into(),
        Register::BX => "get_lo16(ctx->ebx)".into(),
        Register::SP => "get_lo16(ctx->esp)".into(),
        Register::BP => "get_lo16(ctx->ebp)".into(),
        Register::SI => "get_lo16(ctx->esi)".into(),
        Register::DI => "get_lo16(ctx->edi)".into(),
        Register::AL => "get_lo8(ctx->eax)".into(),
        Register::CL => "get_lo8(ctx->ecx)".into(),
        Register::DL => "get_lo8(ctx->edx)".into(),
        Register::BL => "get_lo8(ctx->ebx)".into(),
        Register::AH => "get_hi8(ctx->eax)".into(),
        Register::CH => "get_hi8(ctx->ecx)".into(),
        Register::DH => "get_hi8(ctx->edx)".into(),
        Register::BH => "get_hi8(ctx->ebx)".into(),
        _ => "0u".into(),
    }
}

fn reg_write(r: Register, val: &str) -> String {
    match r {
        Register::EAX => format!("ctx->eax = (uint32_t)({});", val),
        Register::ECX => format!("ctx->ecx = (uint32_t)({});", val),
        Register::EDX => format!("ctx->edx = (uint32_t)({});", val),
        Register::EBX => format!("ctx->ebx = (uint32_t)({});", val),
        Register::ESP => format!("ctx->esp = (uint32_t)({});", val),
        Register::EBP => format!("ctx->ebp = (uint32_t)({});", val),
        Register::ESI => format!("ctx->esi = (uint32_t)({});", val),
        Register::EDI => format!("ctx->edi = (uint32_t)({});", val),
        Register::AX => format!("set_lo16(ctx->eax, (uint16_t)({}));", val),
        Register::CX => format!("set_lo16(ctx->ecx, (uint16_t)({}));", val),
        Register::DX => format!("set_lo16(ctx->edx, (uint16_t)({}));", val),
        Register::BX => format!("set_lo16(ctx->ebx, (uint16_t)({}));", val),
        Register::SP => format!("set_lo16(ctx->esp, (uint16_t)({}));", val),
        Register::BP => format!("set_lo16(ctx->ebp, (uint16_t)({}));", val),
        Register::SI => format!("set_lo16(ctx->esi, (uint16_t)({}));", val),
        Register::DI => format!("set_lo16(ctx->edi, (uint16_t)({}));", val),
        Register::AL => format!("set_lo8(ctx->eax, (uint8_t)({}));", val),
        Register::CL => format!("set_lo8(ctx->ecx, (uint8_t)({}));", val),
        Register::DL => format!("set_lo8(ctx->edx, (uint8_t)({}));", val),
        Register::BL => format!("set_lo8(ctx->ebx, (uint8_t)({}));", val),
        Register::AH => format!("set_hi8(ctx->eax, (uint8_t)({}));", val),
        Register::CH => format!("set_hi8(ctx->ecx, (uint8_t)({}));", val),
        Register::DH => format!("set_hi8(ctx->edx, (uint8_t)({}));", val),
        Register::BH => format!("set_hi8(ctx->ebx, (uint8_t)({}));", val),
        _ => format!("(void)({});", val),
    }
}

fn mem_ea(instr: &Instruction) -> String {
    let mut parts: Vec<String> = Vec::new();
    if instr.segment_prefix() == Register::FS {
        parts.push("ctx->fs_base".into());
    }
    let base = instr.memory_base();
    if base != Register::None {
        parts.push(reg_read(base));
    }
    let idx = instr.memory_index();
    if idx != Register::None {
        let scale = instr.memory_index_scale();
        if scale == 1 {
            parts.push(reg_read(idx));
        } else {
            parts.push(format!("({} * {}u)", reg_read(idx), scale));
        }
    }
    let disp = instr.memory_displacement32();
    if disp != 0 || parts.is_empty() {
        parts.push(format!("0x{:x}u", disp));
    }
    format!("(uint32_t)({})", parts.join(" + "))
}

fn op_bits(instr: &Instruction, op: u32) -> u32 {
    match instr.op_kind(op) {
        OpKind::Register => reg_size_bits(instr.op_register(op)),
        OpKind::Memory => mem_size_bits(instr.memory_size()),
        OpKind::Immediate8 => 8,
        OpKind::Immediate16 => 16,
        OpKind::Immediate8to16 => 16,
        OpKind::Immediate32 | OpKind::Immediate8to32 => 32,
        _ => 32,
    }
}

fn op_imm_u32(instr: &Instruction, op: u32) -> u32 {
    match instr.op_kind(op) {
        OpKind::Immediate8 => instr.immediate8() as u32,
        OpKind::Immediate8_2nd => instr.immediate8_2nd() as u32,
        OpKind::Immediate16 => instr.immediate16() as u32,
        OpKind::Immediate32 => instr.immediate32(),
        OpKind::Immediate8to16 => (instr.immediate8to16() as u16) as u32,
        OpKind::Immediate8to32 => instr.immediate8to32() as u32,
        _ => instr.immediate32(),
    }
}

fn read_op_int(instr: &Instruction, op: u32, bits: u32) -> String {
    match instr.op_kind(op) {
        OpKind::Register => reg_read(instr.op_register(op)),
        OpKind::Memory => {
            let ea = mem_ea(instr);
            match bits {
                8 => format!("rd8(mem, {})", ea),
                16 => format!("rd16(mem, {})", ea),
                32 => format!("rd32(mem, {})", ea),
                64 => format!("rd64(mem, {})", ea),
                _ => format!("rd32(mem, {})", ea),
            }
        }
        _ => {
            let v = op_imm_u32(instr, op);
            match bits {
                8 => format!("(uint8_t)0x{:x}u", v & 0xFF),
                16 => format!("(uint16_t)0x{:x}u", v & 0xFFFF),
                _ => format!("0x{:x}u", v),
            }
        }
    }
}

fn write_op_int(instr: &Instruction, op: u32, bits: u32, val: &str) -> String {
    match instr.op_kind(op) {
        OpKind::Register => reg_write(instr.op_register(op), val),
        OpKind::Memory => {
            let ea = mem_ea(instr);
            match bits {
                8 => format!("wr8(mem, {}, (uint8_t)({}));", ea, val),
                16 => format!("wr16(mem, {}, (uint16_t)({}));", ea, val),
                32 => format!("wr32(mem, {}, (uint32_t)({}));", ea, val),
                64 => format!("wr64(mem, {}, (uint64_t)({}));", ea, val),
                _ => format!("wr32(mem, {}, (uint32_t)({}));", ea, val),
            }
        }
        _ => format!("(void)({});", val),
    }
}

fn read_xmm_src(instr: &Instruction, op: u32) -> String {
    match instr.op_kind(op) {
        OpKind::Register => format!("ctx->xmm[{}]", xmm_idx(instr.op_register(op))),
        OpKind::Memory => format!("rd128(mem, {})", mem_ea(instr)),
        _ => "XmmReg{}".into(),
    }
}

fn read_mm_src(instr: &Instruction, op: u32) -> String {
    match instr.op_kind(op) {
        OpKind::Register => format!("ctx->mm[{}]", mm_idx(instr.op_register(op))),
        OpKind::Memory => format!("MmReg{{ .u64 = rd64(mem, {}) }}", mem_ea(instr)),
        _ => "MmReg{}".into(),
    }
}

fn read_f32_src(instr: &Instruction, op: u32) -> String {
    match instr.op_kind(op) {
        OpKind::Register => format!("ctx->xmm[{}].f32[0]", xmm_idx(instr.op_register(op))),
        OpKind::Memory => format!("rdf32(mem, {})", mem_ea(instr)),
        _ => "0.0f".into(),
    }
}

fn read_f64_src(instr: &Instruction, op: u32) -> String {
    match instr.op_kind(op) {
        OpKind::Register => format!("ctx->xmm[{}].f64[0]", xmm_idx(instr.op_register(op))),
        OpKind::Memory => format!("rdf64(mem, {})", mem_ea(instr)),
        _ => "0.0".into(),
    }
}

fn cc_expr(m: Mnemonic) -> Option<&'static str> {
    match m {
        Mnemonic::Je | Mnemonic::Sete | Mnemonic::Cmove => Some("(ctx->zf != 0)"),
        Mnemonic::Jne | Mnemonic::Setne | Mnemonic::Cmovne => Some("(ctx->zf == 0)"),
        Mnemonic::Jb | Mnemonic::Setb | Mnemonic::Cmovb => Some("(ctx->cf != 0)"),
        Mnemonic::Jae | Mnemonic::Setae | Mnemonic::Cmovae => Some("(ctx->cf == 0)"),
        Mnemonic::Jbe | Mnemonic::Setbe | Mnemonic::Cmovbe => Some("(ctx->cf != 0 || ctx->zf != 0)"),
        Mnemonic::Ja | Mnemonic::Seta | Mnemonic::Cmova => Some("(ctx->cf == 0 && ctx->zf == 0)"),
        Mnemonic::Jl | Mnemonic::Setl | Mnemonic::Cmovl => Some("(ctx->sf != ctx->of)"),
        Mnemonic::Jge | Mnemonic::Setge | Mnemonic::Cmovge => Some("(ctx->sf == ctx->of)"),
        Mnemonic::Jle | Mnemonic::Setle | Mnemonic::Cmovle => Some("(ctx->zf != 0 || ctx->sf != ctx->of)"),
        Mnemonic::Jg | Mnemonic::Setg | Mnemonic::Cmovg => Some("(ctx->zf == 0 && ctx->sf == ctx->of)"),
        Mnemonic::Js | Mnemonic::Sets | Mnemonic::Cmovs => Some("(ctx->sf != 0)"),
        Mnemonic::Jns | Mnemonic::Setns | Mnemonic::Cmovns => Some("(ctx->sf == 0)"),
        Mnemonic::Jo | Mnemonic::Seto | Mnemonic::Cmovo => Some("(ctx->of != 0)"),
        Mnemonic::Jno | Mnemonic::Setno | Mnemonic::Cmovno => Some("(ctx->of == 0)"),
        Mnemonic::Jp | Mnemonic::Setp | Mnemonic::Cmovp => Some("(ctx->pf != 0)"),
        Mnemonic::Jnp | Mnemonic::Setnp | Mnemonic::Cmovnp => Some("(ctx->pf == 0)"),
        _ => None,
    }
}

fn lift_instr(
    instr: &Instruction,
    fi: &FunctionInfo,
    all_funcs: &BTreeSet<u32>,
    pe: &PeImage,
    out: &mut String,
    unhandled: &mut BTreeMap<String, usize>,
) {
    let va = instr.ip32();
    let next_va = instr.next_ip32();
    let m = instr.mnemonic();

    // Check string vs SSE2 disambiguation for Movsd/Cmpsd (16-bit AND 32-bit string operands!)
    let is_string_op = matches!(
        instr.op0_kind(),
        OpKind::MemoryESDI
            | OpKind::MemoryESEDI
            | OpKind::MemorySegSI
            | OpKind::MemorySegESI
            | OpKind::MemorySegDI
            | OpKind::MemorySegEDI
    );

    match m {
        Mnemonic::Nop | Mnemonic::Wait | Mnemonic::Prefetcht0 | Mnemonic::Prefetcht1 | Mnemonic::Prefetcht2 | Mnemonic::Prefetchnta => {
            // no-op
        }
        Mnemonic::Int3 => {
            writeln!(out, "  ctx->eip = 0x{:08x}u; return;", va).unwrap();
        }
        Mnemonic::Cmc => {
            writeln!(out, "  ctx->cf ^= 1u;").unwrap();
        }
        Mnemonic::Clc => {
            writeln!(out, "  ctx->cf = 0;").unwrap();
        }
        Mnemonic::Stc => {
            writeln!(out, "  ctx->cf = 1;").unwrap();
        }
        Mnemonic::Cld => {
            writeln!(out, "  ctx->df = 0;").unwrap();
        }
        Mnemonic::Std => {
            writeln!(out, "  ctx->df = 1;").unwrap();
        }

        // ---------------- Data Movement ----------------
        Mnemonic::Mov => {
            let bits = op_bits(instr, 0);
            let src = read_op_int(instr, 1, bits);
            writeln!(out, "  {}", write_op_int(instr, 0, bits, &src)).unwrap();
        }
        Mnemonic::Movzx => {
            let dst_bits = op_bits(instr, 0);
            let src_bits = op_bits(instr, 1);
            let src = read_op_int(instr, 1, src_bits);
            let cast = if dst_bits == 16 { "(uint16_t)" } else { "(uint32_t)" };
            writeln!(out, "  {}", write_op_int(instr, 0, dst_bits, &format!("{}({})", cast, src))).unwrap();
        }
        Mnemonic::Movsx => {
            let dst_bits = op_bits(instr, 0);
            let src_bits = op_bits(instr, 1);
            let src = read_op_int(instr, 1, src_bits);
            let scast = if src_bits == 8 { "(int8_t)" } else { "(int16_t)" };
            let dcast = if dst_bits == 16 { "(uint16_t)(int16_t)" } else { "(uint32_t)(int32_t)" };
            writeln!(out, "  {}", write_op_int(instr, 0, dst_bits, &format!("{}{}({})", dcast, scast, src))).unwrap();
        }
        Mnemonic::Lea => {
            let dst_bits = op_bits(instr, 0);
            let ea = mem_ea(instr);
            writeln!(out, "  {}", write_op_int(instr, 0, dst_bits, &ea)).unwrap();
        }
        Mnemonic::Xchg => {
            let bits = op_bits(instr, 0);
            if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let src = read_op_int(instr, 1, bits);
                let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
                writeln!(out, "  {{ {} _v = ({})({}); {} _old = __atomic_exchange_n(({}*)(mem + {}), _v, __ATOMIC_SEQ_CST); {} }}",
                    ty, ty, src, ty, ty, ea, write_op_int(instr, 1, bits, "_old")).unwrap();
            } else if instr.op1_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let src = read_op_int(instr, 0, bits);
                let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
                writeln!(out, "  {{ {} _v = ({})({}); {} _old = __atomic_exchange_n(({}*)(mem + {}), _v, __ATOMIC_SEQ_CST); {} }}",
                    ty, ty, src, ty, ty, ea, write_op_int(instr, 0, bits, "_old")).unwrap();
            } else {
                let a = read_op_int(instr, 0, bits);
                let b = read_op_int(instr, 1, bits);
                writeln!(out, "  {{ uint32_t _t = {}; {} {} }}",
                    a, write_op_int(instr, 0, bits, &b), write_op_int(instr, 1, bits, "_t")).unwrap();
            }
        }
        Mnemonic::Cbw => {
            writeln!(out, "  set_lo16(ctx->eax, (uint16_t)(int16_t)(int8_t)get_lo8(ctx->eax));").unwrap();
        }
        Mnemonic::Cwde => {
            writeln!(out, "  ctx->eax = (uint32_t)(int32_t)(int16_t)get_lo16(ctx->eax);").unwrap();
        }
        Mnemonic::Cdq => {
            writeln!(out, "  ctx->edx = ((int32_t)ctx->eax < 0) ? 0xFFFFFFFFu : 0u;").unwrap();
        }
        Mnemonic::Lahf => {
            writeln!(out, "  set_hi8(ctx->eax, pack_lahf(ctx));").unwrap();
        }
        Mnemonic::Sahf => {
            writeln!(out, "  unpack_sahf(ctx, get_hi8(ctx->eax));").unwrap();
        }
        Mnemonic::Push => {
            let bits = op_bits(instr, 0);
            if bits == 16 && instr.op0_kind() != OpKind::Immediate8to32 {
                let v = read_op_int(instr, 0, 16);
                writeln!(out, "  push16(ctx, (uint16_t)({}));", v).unwrap();
            } else {
                let v = read_op_int(instr, 0, 32);
                writeln!(out, "  push32(ctx, (uint32_t)({}));", v).unwrap();
            }
        }
        Mnemonic::Pop => {
            let bits = op_bits(instr, 0);
            if bits == 16 {
                writeln!(out, "  {{ uint16_t _p = pop16(ctx); {} }}", write_op_int(instr, 0, 16, "_p")).unwrap();
            } else {
                // Note: pop [esp + disp] evaluates EA AFTER esp += 4 on x86!
                writeln!(out, "  {{ uint32_t _p = pop32(ctx); {} }}", write_op_int(instr, 0, 32, "_p")).unwrap();
            }
        }
        Mnemonic::Pushad => {
            writeln!(out, "  {{ uint32_t _sp = ctx->esp; push32(ctx, ctx->eax); push32(ctx, ctx->ecx); push32(ctx, ctx->edx); push32(ctx, ctx->ebx); push32(ctx, _sp); push32(ctx, ctx->ebp); push32(ctx, ctx->esi); push32(ctx, ctx->edi); }}").unwrap();
        }
        Mnemonic::Popad => {
            writeln!(out, "  ctx->edi = pop32(ctx); ctx->esi = pop32(ctx); ctx->ebp = pop32(ctx); ctx->esp += 4; ctx->ebx = pop32(ctx); ctx->edx = pop32(ctx); ctx->ecx = pop32(ctx); ctx->eax = pop32(ctx);").unwrap();
        }
        Mnemonic::Pushfd => {
            writeln!(out, "  push32(ctx, pack_eflags(ctx));").unwrap();
        }
        Mnemonic::Popfd => {
            writeln!(out, "  unpack_eflags(ctx, pop32(ctx));").unwrap();
        }
        Mnemonic::Leave => {
            writeln!(out, "  ctx->esp = ctx->ebp; ctx->ebp = pop32(ctx);").unwrap();
        }

        // ---------------- Conditional Moves & Sets ----------------
        Mnemonic::Cmova | Mnemonic::Cmovae | Mnemonic::Cmovb | Mnemonic::Cmovbe | Mnemonic::Cmove
        | Mnemonic::Cmovg | Mnemonic::Cmovge | Mnemonic::Cmovl | Mnemonic::Cmovle | Mnemonic::Cmovne
        | Mnemonic::Cmovno | Mnemonic::Cmovnp | Mnemonic::Cmovns | Mnemonic::Cmovo | Mnemonic::Cmovp | Mnemonic::Cmovs => {
            let cond = cc_expr(m).unwrap();
            let bits = op_bits(instr, 0);
            let src = read_op_int(instr, 1, bits);
            writeln!(out, "  if ({}) {{ {} }}", cond, write_op_int(instr, 0, bits, &src)).unwrap();
        }
        Mnemonic::Seta | Mnemonic::Setae | Mnemonic::Setb | Mnemonic::Setbe | Mnemonic::Sete
        | Mnemonic::Setg | Mnemonic::Setge | Mnemonic::Setl | Mnemonic::Setle | Mnemonic::Setne
        | Mnemonic::Setno | Mnemonic::Setnp | Mnemonic::Setns | Mnemonic::Seto | Mnemonic::Setp | Mnemonic::Sets => {
            let cond = cc_expr(m).unwrap();
            writeln!(out, "  {}", write_op_int(instr, 0, 8, &format!("({} ? 1u : 0u)", cond))).unwrap();
        }

        // ---------------- Integer ALU ----------------
        Mnemonic::Add | Mnemonic::Adc | Mnemonic::Sub | Mnemonic::Sbb => {
            let bits = op_bits(instr, 0);
            let fn_name = match (m, bits) {
                (Mnemonic::Add, 8) => "alu_add8", (Mnemonic::Add, 16) => "alu_add16", (Mnemonic::Add, _) => "alu_add32",
                (Mnemonic::Adc, 8) => "alu_adc8", (Mnemonic::Adc, 16) => "alu_adc16", (Mnemonic::Adc, _) => "alu_adc32",
                (Mnemonic::Sub, 8) => "alu_sub8", (Mnemonic::Sub, 16) => "alu_sub16", (Mnemonic::Sub, _) => "alu_sub32",
                (Mnemonic::Sbb, 8) => "alu_sbb8", (Mnemonic::Sbb, 16) => "alu_sbb16", (Mnemonic::Sbb, _) => "alu_sbb32",
                _ => unreachable!(),
            };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            let src = read_op_int(instr, 1, bits);
            if instr.has_lock_prefix() && instr.op0_kind() == OpKind::Memory && m == Mnemonic::Add {
                let ea = mem_ea(instr);
                writeln!(out, "  {{ {} _s = ({})({}); {} _old = __atomic_fetch_add(({}*)(mem + {}), _s, __ATOMIC_SEQ_CST); (void){}(ctx, _old, _s); }}",
                    ty, ty, src, ty, ty, ea, fn_name).unwrap();
            } else if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, {}(mem, _ea), ({})({}))); }}",
                    ea, wr, fn_name, rd, ty, src).unwrap();
            } else {
                let dst = read_op_int(instr, 0, bits);
                let expr = format!("{}(ctx, ({})({}), ({})({}))", fn_name, ty, dst, ty, src);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &expr)).unwrap();
            }
        }
        Mnemonic::Cmp => {
            let bits = op_bits(instr, 0);
            let fn_name = match bits { 8 => "alu_sub8", 16 => "alu_sub16", _ => "alu_sub32" };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            let a = read_op_int(instr, 0, bits);
            let b = read_op_int(instr, 1, bits);
            writeln!(out, "  (void){}(ctx, ({})({}), ({})({}));", fn_name, ty, a, ty, b).unwrap();
        }
        Mnemonic::And | Mnemonic::Or | Mnemonic::Xor => {
            let bits = op_bits(instr, 0);
            let fn_name = match bits { 8 => "alu_logic8", 16 => "alu_logic16", _ => "alu_logic32" };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            let op_ch = match m { Mnemonic::And => "&", Mnemonic::Or => "|", _ => "^" };
            // Fast idiom: xor reg, reg
            if m == Mnemonic::Xor && instr.op0_kind() == OpKind::Register && instr.op1_kind() == OpKind::Register && instr.op0_register() == instr.op1_register() {
                writeln!(out, "  {} (void){}(ctx, 0);", write_op_int(instr, 0, bits, "0"), fn_name).unwrap();
            } else if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let src = read_op_int(instr, 1, bits);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, ({})({}(mem, _ea) {} ({})({})))); }}",
                    ea, wr, fn_name, ty, rd, op_ch, ty, src).unwrap();
            } else {
                let a = read_op_int(instr, 0, bits);
                let b = read_op_int(instr, 1, bits);
                let expr = format!("{}(ctx, ({})(({})({}) {} ({})({})))", fn_name, ty, ty, a, op_ch, ty, b);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &expr)).unwrap();
            }
        }
        Mnemonic::Test => {
            let bits = op_bits(instr, 0);
            let fn_name = match bits { 8 => "alu_logic8", 16 => "alu_logic16", _ => "alu_logic32" };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            let a = read_op_int(instr, 0, bits);
            let b = read_op_int(instr, 1, bits);
            writeln!(out, "  (void){}(ctx, ({})(({})({}) & ({})({})));", fn_name, ty, ty, a, ty, b).unwrap();
        }
        Mnemonic::Inc | Mnemonic::Dec => {
            let bits = op_bits(instr, 0);
            let fn_name = match (m, bits) {
                (Mnemonic::Inc, 8) => "alu_inc8", (Mnemonic::Inc, 16) => "alu_inc16", (Mnemonic::Inc, _) => "alu_inc32",
                (Mnemonic::Dec, 8) => "alu_dec8", (Mnemonic::Dec, 16) => "alu_dec16", (Mnemonic::Dec, _) => "alu_dec32",
                _ => unreachable!(),
            };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            if instr.has_lock_prefix() && instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let delta = if m == Mnemonic::Inc { "1" } else { "-1" };
                writeln!(out, "  {{ {} _old = __atomic_fetch_add(({}*)(mem + {}), ({})({}), __ATOMIC_SEQ_CST); (void){}(ctx, _old); }}",
                    ty, ty, ea, ty, delta, fn_name).unwrap();
            } else if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, {}(mem, _ea))); }}", ea, wr, fn_name, rd).unwrap();
            } else {
                let a = read_op_int(instr, 0, bits);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &format!("{}(ctx, ({})({}))", fn_name, ty, a))).unwrap();
            }
        }
        Mnemonic::Neg => {
            let bits = op_bits(instr, 0);
            let fn_name = match bits { 8 => "alu_neg8", 16 => "alu_neg16", _ => "alu_neg32" };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, {}(mem, _ea))); }}", ea, wr, fn_name, rd).unwrap();
            } else {
                let a = read_op_int(instr, 0, bits);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &format!("{}(ctx, ({})({}))", fn_name, ty, a))).unwrap();
            }
        }
        Mnemonic::Not => {
            let bits = op_bits(instr, 0);
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, ({})(~{}(mem, _ea))); }}", ea, wr, ty, rd).unwrap();
            } else {
                let a = read_op_int(instr, 0, bits);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &format!("~({})({})", ty, a))).unwrap();
            }
        }

        // ---------------- Multiply / Divide ----------------
        Mnemonic::Mul => {
            let bits = op_bits(instr, 0);
            let s = read_op_int(instr, 0, bits);
            match bits {
                8 => writeln!(out, "  {{ uint16_t _r = (uint16_t)get_lo8(ctx->eax) * (uint16_t)(uint8_t)({}); set_lo16(ctx->eax, _r); ctx->cf = ctx->of = ((_r >> 8) != 0); }}", s).unwrap(),
                16 => writeln!(out, "  {{ uint32_t _r = (uint32_t)get_lo16(ctx->eax) * (uint32_t)(uint16_t)({}); set_lo16(ctx->eax, (uint16_t)_r); set_lo16(ctx->edx, (uint16_t)(_r >> 16)); ctx->cf = ctx->of = ((_r >> 16) != 0); }}", s).unwrap(),
                _ => writeln!(out, "  {{ uint64_t _r = (uint64_t)ctx->eax * (uint64_t)(uint32_t)({}); ctx->eax = (uint32_t)_r; ctx->edx = (uint32_t)(_r >> 32); ctx->cf = ctx->of = (ctx->edx != 0); }}", s).unwrap(),
            }
        }
        Mnemonic::Imul => {
            let n = instr.op_count();
            let bits = op_bits(instr, 0);
            if n == 1 {
                let s = read_op_int(instr, 0, bits);
                match bits {
                    8 => writeln!(out, "  {{ int16_t _r = (int16_t)(int8_t)get_lo8(ctx->eax) * (int16_t)(int8_t)({}); set_lo16(ctx->eax, (uint16_t)_r); ctx->cf = ctx->of = (_r != (int16_t)(int8_t)_r); }}", s).unwrap(),
                    16 => writeln!(out, "  {{ int32_t _r = (int32_t)(int16_t)get_lo16(ctx->eax) * (int32_t)(int16_t)({}); set_lo16(ctx->eax, (uint16_t)_r); set_lo16(ctx->edx, (uint16_t)((uint32_t)_r >> 16)); ctx->cf = ctx->of = (_r != (int32_t)(int16_t)_r); }}", s).unwrap(),
                    _ => writeln!(out, "  {{ int64_t _r = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t)({}); ctx->eax = (uint32_t)_r; ctx->edx = (uint32_t)((uint64_t)_r >> 32); ctx->cf = ctx->of = (_r != (int64_t)(int32_t)_r); }}", s).unwrap(),
                }
            } else {
                let a = if n == 2 { read_op_int(instr, 0, bits) } else { read_op_int(instr, 1, bits) };
                let b = if n == 2 { read_op_int(instr, 1, bits) } else { read_op_int(instr, 2, bits) };
                if bits == 16 {
                    writeln!(out, "  {{ int32_t _r = (int32_t)(int16_t)({}) * (int32_t)(int16_t)({}); {} ctx->cf = ctx->of = (_r != (int32_t)(int16_t)_r); }}",
                        a, b, write_op_int(instr, 0, 16, "(uint16_t)_r")).unwrap();
                } else {
                    writeln!(out, "  {{ int64_t _r = (int64_t)(int32_t)({}) * (int64_t)(int32_t)({}); {} ctx->cf = ctx->of = (_r != (int64_t)(int32_t)_r); }}",
                        a, b, write_op_int(instr, 0, 32, "(uint32_t)_r")).unwrap();
                }
            }
        }
        Mnemonic::Div => {
            let bits = op_bits(instr, 0);
            let s = read_op_int(instr, 0, bits);
            match bits {
                8 => writeln!(out, "  {{ uint16_t _num = get_lo16(ctx->eax); uint8_t _d = (uint8_t)({}); set_lo8(ctx->eax, (uint8_t)(_num / _d)); set_hi8(ctx->eax, (uint8_t)(_num % _d)); }}", s).unwrap(),
                16 => writeln!(out, "  {{ uint32_t _num = ((uint32_t)get_lo16(ctx->edx) << 16) | get_lo16(ctx->eax); uint16_t _d = (uint16_t)({}); set_lo16(ctx->eax, (uint16_t)(_num / _d)); set_lo16(ctx->edx, (uint16_t)(_num % _d)); }}", s).unwrap(),
                _ => writeln!(out, "  {{ uint64_t _num = ((uint64_t)ctx->edx << 32) | ctx->eax; uint32_t _d = (uint32_t)({}); ctx->eax = (uint32_t)(_num / _d); ctx->edx = (uint32_t)(_num % _d); }}", s).unwrap(),
            }
        }
        Mnemonic::Idiv => {
            let bits = op_bits(instr, 0);
            let s = read_op_int(instr, 0, bits);
            match bits {
                8 => writeln!(out, "  {{ int16_t _num = (int16_t)get_lo16(ctx->eax); int8_t _d = (int8_t)({}); set_lo8(ctx->eax, (uint8_t)(_num / _d)); set_hi8(ctx->eax, (uint8_t)(_num % _d)); }}", s).unwrap(),
                16 => writeln!(out, "  {{ int32_t _num = (int32_t)(((uint32_t)get_lo16(ctx->edx) << 16) | get_lo16(ctx->eax)); int16_t _d = (int16_t)({}); set_lo16(ctx->eax, (uint16_t)(_num / _d)); set_lo16(ctx->edx, (uint16_t)(_num % _d)); }}", s).unwrap(),
                _ => writeln!(out, "  {{ int64_t _num = (int64_t)(((uint64_t)ctx->edx << 32) | ctx->eax); int32_t _d = (int32_t)({}); ctx->eax = (uint32_t)(_num / _d); ctx->edx = (uint32_t)(_num % _d); }}", s).unwrap(),
            }
        }

        // ---------------- Shifts & Rotates ----------------
        Mnemonic::Shl | Mnemonic::Sal | Mnemonic::Shr | Mnemonic::Sar | Mnemonic::Rol | Mnemonic::Ror | Mnemonic::Rcl | Mnemonic::Rcr => {
            let bits = op_bits(instr, 0);
            let cnt = read_op_int(instr, 1, 8);
            let fn_name = match (m, bits) {
                (Mnemonic::Shl | Mnemonic::Sal, 8) => "alu_shl8",
                (Mnemonic::Shl | Mnemonic::Sal, 16) => "alu_shl16",
                (Mnemonic::Shl | Mnemonic::Sal, _) => "alu_shl32",
                (Mnemonic::Shr, 8) => "alu_shr8",
                (Mnemonic::Shr, 16) => "alu_shr16",
                (Mnemonic::Shr, _) => "alu_shr32",
                (Mnemonic::Sar, 8) => "alu_sar8",
                (Mnemonic::Sar, 16) => "alu_sar16",
                (Mnemonic::Sar, _) => "alu_sar32",
                (Mnemonic::Rol, 8) => "alu_rol8",
                (Mnemonic::Rol, 16) => "alu_rol16",
                (Mnemonic::Rol, _) => "alu_rol32",
                (Mnemonic::Ror, 8) => "alu_ror8",
                (Mnemonic::Ror, 16) => "alu_ror16",
                (Mnemonic::Ror, _) => "alu_ror32",
                (Mnemonic::Rcl, _) => "alu_rcl32",
                (Mnemonic::Rcr, _) => "alu_rcr32",
                _ => unreachable!(),
            };
            let ty = match bits { 8 => "uint8_t", 16 => "uint16_t", _ => "uint32_t" };
            if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = match bits { 8 => "rd8", 16 => "rd16", _ => "rd32" };
                let wr = match bits { 8 => "wr8", 16 => "wr16", _ => "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, {}(mem, _ea), (uint8_t)({}))); }}", ea, wr, fn_name, rd, cnt).unwrap();
            } else {
                let dst = read_op_int(instr, 0, bits);
                let expr = format!("{}(ctx, ({})({}), (uint8_t)({}))", fn_name, ty, dst, cnt);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &expr)).unwrap();
            }
        }
        Mnemonic::Shld | Mnemonic::Shrd => {
            let bits = op_bits(instr, 0);
            let fn_name = match (m, bits) {
                (Mnemonic::Shld, 16) => "alu_shld16",
                (Mnemonic::Shld, _) => "alu_shld32",
                (Mnemonic::Shrd, 16) => "alu_shrd16",
                (Mnemonic::Shrd, _) => "alu_shrd32",
                _ => unreachable!(),
            };
            let ty = if bits == 16 { "uint16_t" } else { "uint32_t" };
            let src = read_op_int(instr, 1, bits);
            let cnt = read_op_int(instr, 2, 8);
            if instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let rd = if bits == 16 { "rd16" } else { "rd32" };
                let wr = if bits == 16 { "wr16" } else { "wr32" };
                writeln!(out, "  {{ uint32_t _ea = {}; {}(mem, _ea, {}(ctx, {}(mem, _ea), ({})({}), (uint8_t)({}))); }}",
                    ea, wr, fn_name, rd, ty, src, cnt).unwrap();
            } else {
                let dst = read_op_int(instr, 0, bits);
                let expr = format!("{}(ctx, ({})({}), ({})({}), (uint8_t)({}))", fn_name, ty, dst, ty, src, cnt);
                writeln!(out, "  {}", write_op_int(instr, 0, bits, &expr)).unwrap();
            }
        }

        // ---------------- String Instructions ----------------
        Mnemonic::Movsb | Mnemonic::Movsw | Mnemonic::Movsd if m != Mnemonic::Movsd || is_string_op => {
            let (sz, rd, wr) = match m {
                Mnemonic::Movsb => (1, "rd8", "wr8"),
                Mnemonic::Movsw => (2, "rd16", "wr16"),
                _ => (4, "rd32", "wr32"),
            };
            if instr.has_rep_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ {}(mem, ctx->edi, {}(mem, ctx->esi)); ctx->esi += (uint32_t)_step; ctx->edi += (uint32_t)_step; --ctx->ecx; }} }}", sz, sz, wr, rd).unwrap();
            } else {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; {}(mem, ctx->edi, {}(mem, ctx->esi)); ctx->esi += (uint32_t)_step; ctx->edi += (uint32_t)_step; }}", sz, sz, wr, rd).unwrap();
            }
        }
        Mnemonic::Stosb | Mnemonic::Stosw | Mnemonic::Stosd => {
            let (sz, wr, val) = match m {
                Mnemonic::Stosb => (1, "wr8", "get_lo8(ctx->eax)"),
                Mnemonic::Stosw => (2, "wr16", "get_lo16(ctx->eax)"),
                _ => (4, "wr32", "ctx->eax"),
            };
            if instr.has_rep_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; auto _v = {}; while (ctx->ecx) {{ {}(mem, ctx->edi, _v); ctx->edi += (uint32_t)_step; --ctx->ecx; }} }}", sz, sz, val, wr).unwrap();
            } else {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; {}(mem, ctx->edi, {}); ctx->edi += (uint32_t)_step; }}", sz, sz, wr, val).unwrap();
            }
        }
        Mnemonic::Lodsb | Mnemonic::Lodsw | Mnemonic::Lodsd => {
            let (sz, rd, dst_reg) = match m {
                Mnemonic::Lodsb => (1, "rd8", Register::AL),
                Mnemonic::Lodsw => (2, "rd16", Register::AX),
                _ => (4, "rd32", Register::EAX),
            };
            if instr.has_rep_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ {} ctx->esi += (uint32_t)_step; --ctx->ecx; }} }}",
                    sz, sz, reg_write(dst_reg, &format!("{}(mem, ctx->esi)", rd))).unwrap();
            } else {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; {} ctx->esi += (uint32_t)_step; }}",
                    sz, sz, reg_write(dst_reg, &format!("{}(mem, ctx->esi)", rd))).unwrap();
            }
        }
        Mnemonic::Cmpsb | Mnemonic::Cmpsw | Mnemonic::Cmpsd if m != Mnemonic::Cmpsd || is_string_op => {
            let (sz, rd, subf) = match m {
                Mnemonic::Cmpsb => (1, "rd8", "alu_sub8"),
                Mnemonic::Cmpsw => (2, "rd16", "alu_sub16"),
                _ => (4, "rd32", "alu_sub32"),
            };
            if instr.has_repe_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ (void){}(ctx, {}(mem, ctx->esi), {}(mem, ctx->edi)); ctx->esi += (uint32_t)_step; ctx->edi += (uint32_t)_step; --ctx->ecx; if (!ctx->zf) break; }} }}", sz, sz, subf, rd, rd).unwrap();
            } else if instr.has_repne_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ (void){}(ctx, {}(mem, ctx->esi), {}(mem, ctx->edi)); ctx->esi += (uint32_t)_step; ctx->edi += (uint32_t)_step; --ctx->ecx; if (ctx->zf) break; }} }}", sz, sz, subf, rd, rd).unwrap();
            } else {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; (void){}(ctx, {}(mem, ctx->esi), {}(mem, ctx->edi)); ctx->esi += (uint32_t)_step; ctx->edi += (uint32_t)_step; }}", sz, sz, subf, rd, rd).unwrap();
            }
        }
        Mnemonic::Scasb | Mnemonic::Scasw | Mnemonic::Scasd => {
            let (sz, rd, subf, aval) = match m {
                Mnemonic::Scasb => (1, "rd8", "alu_sub8", "get_lo8(ctx->eax)"),
                Mnemonic::Scasw => (2, "rd16", "alu_sub16", "get_lo16(ctx->eax)"),
                _ => (4, "rd32", "alu_sub32", "ctx->eax"),
            };
            if instr.has_repe_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ (void){}(ctx, {}, {}(mem, ctx->edi)); ctx->edi += (uint32_t)_step; --ctx->ecx; if (!ctx->zf) break; }} }}", sz, sz, subf, aval, rd).unwrap();
            } else if instr.has_repne_prefix() {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; while (ctx->ecx) {{ (void){}(ctx, {}, {}(mem, ctx->edi)); ctx->edi += (uint32_t)_step; --ctx->ecx; if (ctx->zf) break; }} }}", sz, sz, subf, aval, rd).unwrap();
            } else {
                writeln!(out, "  {{ int32_t _step = ctx->df ? -{} : {}; (void){}(ctx, {}, {}(mem, ctx->edi)); ctx->edi += (uint32_t)_step; }}", sz, sz, subf, aval, rd).unwrap();
            }
        }

        // ---------------- Control Flow ----------------
        Mnemonic::Je | Mnemonic::Jne | Mnemonic::Jb | Mnemonic::Jae | Mnemonic::Jbe | Mnemonic::Ja
        | Mnemonic::Jl | Mnemonic::Jge | Mnemonic::Jle | Mnemonic::Jg | Mnemonic::Js | Mnemonic::Jns
        | Mnemonic::Jo | Mnemonic::Jno | Mnemonic::Jp | Mnemonic::Jnp => {
            let cond = cc_expr(m).unwrap();
            let tgt = instr.near_branch32();
            if fi.instructions.contains_key(&tgt) {
                writeln!(out, "  if ({}) goto L_{:08x};", cond, tgt).unwrap();
            } else if all_funcs.contains(&tgt) {
                writeln!(out, "  if ({}) {{ sub_{:08x}(ctx); return; }}", cond, tgt).unwrap();
            } else {
                writeln!(out, "  if ({}) {{ dispatch_tail(ctx, 0x{:08x}u); return; }}", cond, tgt).unwrap();
            }
        }
        Mnemonic::Loop => {
            let tgt = instr.near_branch32();
            if fi.instructions.contains_key(&tgt) {
                writeln!(out, "  if (--ctx->ecx != 0) goto L_{:08x};", tgt).unwrap();
            } else {
                writeln!(out, "  if (--ctx->ecx != 0) {{ dispatch_tail(ctx, 0x{:08x}u); return; }}", tgt).unwrap();
            }
        }
        Mnemonic::Loope => {
            let tgt = instr.near_branch32();
            if fi.instructions.contains_key(&tgt) {
                writeln!(out, "  if (--ctx->ecx != 0 && ctx->zf) goto L_{:08x};", tgt).unwrap();
            } else {
                writeln!(out, "  if (--ctx->ecx != 0 && ctx->zf) {{ dispatch_tail(ctx, 0x{:08x}u); return; }}", tgt).unwrap();
            }
        }
        Mnemonic::Loopne => {
            let tgt = instr.near_branch32();
            if fi.instructions.contains_key(&tgt) {
                writeln!(out, "  if (--ctx->ecx != 0 && !ctx->zf) goto L_{:08x};", tgt).unwrap();
            } else {
                writeln!(out, "  if (--ctx->ecx != 0 && !ctx->zf) {{ dispatch_tail(ctx, 0x{:08x}u); return; }}", tgt).unwrap();
            }
        }
        Mnemonic::Jecxz => {
            let tgt = instr.near_branch32();
            if fi.instructions.contains_key(&tgt) {
                writeln!(out, "  if (ctx->ecx == 0) goto L_{:08x};", tgt).unwrap();
            } else {
                writeln!(out, "  if (ctx->ecx == 0) {{ dispatch_tail(ctx, 0x{:08x}u); return; }}", tgt).unwrap();
            }
        }
        Mnemonic::Jmp => {
            if instr.op0_kind() == OpKind::NearBranch32 || instr.op0_kind() == OpKind::NearBranch16 {
                let tgt = instr.near_branch32();
                if let Some(&tc) = fi.tail_calls.get(&va) {
                    if all_funcs.contains(&tc) {
                        writeln!(out, "  sub_{:08x}(ctx); return;", tc).unwrap();
                    } else {
                        writeln!(out, "  dispatch_tail(ctx, 0x{:08x}u); return;", tc).unwrap();
                    }
                } else if fi.instructions.contains_key(&tgt) {
                    writeln!(out, "  goto L_{:08x};", tgt).unwrap();
                } else if all_funcs.contains(&tgt) {
                    writeln!(out, "  sub_{:08x}(ctx); return;", tgt).unwrap();
                } else {
                    writeln!(out, "  dispatch_tail(ctx, 0x{:08x}u); return;", tgt).unwrap();
                }
            } else if let Some(jt) = fi.jump_tables.get(&va) {
                let idx_expr = reg_read(jt.index_reg);
                writeln!(out, "  switch ({}) {{", idx_expr).unwrap();
                for (i, &t) in jt.targets.iter().enumerate() {
                    if fi.instructions.contains_key(&t) {
                        writeln!(out, "    case {}u: goto L_{:08x};", i, t).unwrap();
                    } else {
                        writeln!(out, "    case {}u: dispatch_tail(ctx, 0x{:08x}u); return;", i, t).unwrap();
                    }
                }
                writeln!(out, "    default: dispatch_tail(ctx, rd32(mem, (uint32_t)(0x{:08x}u + {} * 4u))); return;", jt.table_va, idx_expr).unwrap();
                writeln!(out, "  }}").unwrap();
            } else {
                // Indirect jump (IAT thunk or virtual/delegate tail call)
                let tgt = read_op_int(instr, 0, 32);
                writeln!(out, "  ctx->eip = 0x{:08x}u; dispatch_tail(ctx, {}); return;", va, tgt).unwrap();
            }
        }
        Mnemonic::Call => {
            if instr.op0_kind() == OpKind::NearBranch32 || instr.op0_kind() == OpKind::NearBranch16 {
                let tgt = instr.near_branch32();
                if tgt == next_va {
                    // PIC idiom: call $+5
                    writeln!(out, "  push32(ctx, 0x{:08x}u);", next_va).unwrap();
                } else if all_funcs.contains(&tgt) {
                    writeln!(out, "  push32(ctx, 0x{:08x}u); sub_{:08x}(ctx);", next_va, tgt).unwrap();
                } else {
                    writeln!(out, "  push32(ctx, 0x{:08x}u); dispatch_call(ctx, 0x{:08x}u);", next_va, tgt).unwrap();
                }
            } else {
                let tgt = read_op_int(instr, 0, 32);
                let _ = pe;
                writeln!(out, "  {{ uint32_t _t = {}; ctx->eip = 0x{:08x}u; push32(ctx, 0x{:08x}u); dispatch_call(ctx, _t); }}", tgt, va, next_va).unwrap();
            }
        }
        Mnemonic::Ret => {
            let imm = if instr.op_count() > 0 { op_imm_u32(instr, 0) } else { 0 };
            if imm > 0 {
                writeln!(out, "  ctx->esp += {}u; return;", 4 + imm).unwrap();
            } else {
                writeln!(out, "  ctx->esp += 4u; return;").unwrap();
            }
        }

        // ---------------- x87 FPU ----------------
        Mnemonic::Fld => {
            if instr.op0_kind() == OpKind::Register {
                let idx = st_idx(instr.op_register(0));
                writeln!(out, "  {{ double _v = fpu_st(ctx, {}); fpu_push(ctx, _v); }}", idx).unwrap();
            } else {
                let ea = mem_ea(instr);
                let bits = mem_size_bits(instr.memory_size());
                match bits {
                    32 => writeln!(out, "  fpu_push(ctx, (double)rdf32(mem, {}));", ea).unwrap(),
                    64 => writeln!(out, "  fpu_push(ctx, rdf64(mem, {}));", ea).unwrap(),
                    _ => writeln!(out, "  fpu_push(ctx, rdf64(mem, {}));", ea).unwrap(),
                }
            }
        }
        Mnemonic::Fldz => writeln!(out, "  fpu_push(ctx, 0.0);").unwrap(),
        Mnemonic::Fld1 => writeln!(out, "  fpu_push(ctx, 1.0);").unwrap(),
        Mnemonic::Fild => {
            let ea = mem_ea(instr);
            let bits = mem_size_bits(instr.memory_size());
            match bits {
                16 => writeln!(out, "  fpu_push(ctx, (double)(int16_t)rd16(mem, {}));", ea).unwrap(),
                64 => writeln!(out, "  fpu_push(ctx, (double)(int64_t)rd64(mem, {}));", ea).unwrap(),
                _ => writeln!(out, "  fpu_push(ctx, (double)(int32_t)rd32(mem, {}));", ea).unwrap(),
            }
        }
        Mnemonic::Fst | Mnemonic::Fstp => {
            let pop = m == Mnemonic::Fstp;
            if instr.op0_kind() == OpKind::Register {
                let idx = st_idx(instr.op_register(0));
                if pop {
                    writeln!(out, "  {{ double _v = fpu_st(ctx, 0); fpu_st(ctx, {}) = _v; (void)fpu_pop(ctx); }}", idx).unwrap();
                } else {
                    writeln!(out, "  fpu_st(ctx, {}) = fpu_st(ctx, 0);", idx).unwrap();
                }
            } else {
                let ea = mem_ea(instr);
                let bits = mem_size_bits(instr.memory_size());
                let get = if pop { "fpu_pop(ctx)" } else { "fpu_st(ctx, 0)" };
                match bits {
                    32 => writeln!(out, "  wrf32(mem, {}, (float)({}));", ea, get).unwrap(),
                    _ => writeln!(out, "  wrf64(mem, {}, {});", ea, get).unwrap(),
                }
            }
        }
        Mnemonic::Fistp | Mnemonic::Fisttp => {
            let ea = mem_ea(instr);
            let bits = mem_size_bits(instr.memory_size());
            let expr = if m == Mnemonic::Fisttp {
                "(int64_t)std::trunc(fpu_pop(ctx))"
            } else {
                "fpu_round_to_int(ctx, fpu_pop(ctx))"
            };
            match bits {
                16 => writeln!(out, "  wr16(mem, {}, (uint16_t)(int16_t)({}));", ea, expr).unwrap(),
                64 => writeln!(out, "  wr64(mem, {}, (uint64_t)({}));", ea, expr).unwrap(),
                _ => writeln!(out, "  wr32(mem, {}, (uint32_t)(int32_t)({}));", ea, expr).unwrap(),
            }
        }
        Mnemonic::Fxch => {
            let idx = if instr.op_count() >= 2 {
                st_idx(instr.op_register(1))
            } else if instr.op_count() == 1 {
                st_idx(instr.op_register(0))
            } else {
                1
            };
            writeln!(out, "  std::swap(fpu_st(ctx, 0), fpu_st(ctx, {}));", idx).unwrap();
        }
        Mnemonic::Fadd | Mnemonic::Faddp | Mnemonic::Fsub | Mnemonic::Fsubp | Mnemonic::Fsubr | Mnemonic::Fsubrp
        | Mnemonic::Fmul | Mnemonic::Fmulp | Mnemonic::Fdiv | Mnemonic::Fdivp | Mnemonic::Fdivr | Mnemonic::Fdivrp => {
            let pop = matches!(m, Mnemonic::Faddp | Mnemonic::Fsubp | Mnemonic::Fsubrp | Mnemonic::Fmulp | Mnemonic::Fdivp | Mnemonic::Fdivrp);
            let rev = matches!(m, Mnemonic::Fsubr | Mnemonic::Fsubrp | Mnemonic::Fdivr | Mnemonic::Fdivrp);
            let op_ch = match m {
                Mnemonic::Fadd | Mnemonic::Faddp => "+",
                Mnemonic::Fsub | Mnemonic::Fsubp | Mnemonic::Fsubr | Mnemonic::Fsubrp => "-",
                Mnemonic::Fmul | Mnemonic::Fmulp => "*",
                _ => "/",
            };
            if instr.op_count() == 1 && instr.op0_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                let bits = mem_size_bits(instr.memory_size());
                let memv = if bits == 32 { format!("(double)rdf32(mem, {})", ea) } else { format!("rdf64(mem, {})", ea) };
                if rev {
                    writeln!(out, "  fpu_st(ctx, 0) = {} {} fpu_st(ctx, 0);", memv, op_ch).unwrap();
                } else {
                    writeln!(out, "  fpu_st(ctx, 0) = fpu_st(ctx, 0) {} {};", op_ch, memv).unwrap();
                }
            } else {
                let dst = if instr.op_count() >= 1 { st_idx(instr.op_register(0)) } else { 1 };
                let src = if instr.op_count() >= 2 { st_idx(instr.op_register(1)) } else { 0 };
                if rev {
                    writeln!(out, "  fpu_st(ctx, {}) = fpu_st(ctx, {}) {} fpu_st(ctx, {});", dst, src, op_ch, dst).unwrap();
                } else {
                    writeln!(out, "  fpu_st(ctx, {}) = fpu_st(ctx, {}) {} fpu_st(ctx, {});", dst, dst, op_ch, src).unwrap();
                }
                if pop {
                    writeln!(out, "  (void)fpu_pop(ctx);").unwrap();
                }
            }
        }
        Mnemonic::Fiadd | Mnemonic::Fisub | Mnemonic::Fimul | Mnemonic::Fidiv => {
            let ea = mem_ea(instr);
            let bits = mem_size_bits(instr.memory_size());
            let iv = if bits == 16 { format!("(double)(int16_t)rd16(mem, {})", ea) } else { format!("(double)(int32_t)rd32(mem, {})", ea) };
            let op_ch = match m {
                Mnemonic::Fiadd => "+",
                Mnemonic::Fisub => "-",
                Mnemonic::Fimul => "*",
                _ => "/",
            };
            writeln!(out, "  fpu_st(ctx, 0) = fpu_st(ctx, 0) {} {};", op_ch, iv).unwrap();
        }
        Mnemonic::Fchs => writeln!(out, "  fpu_st(ctx, 0) = -fpu_st(ctx, 0);").unwrap(),
        Mnemonic::Fabs => writeln!(out, "  fpu_st(ctx, 0) = std::fabs(fpu_st(ctx, 0));").unwrap(),
        Mnemonic::Fsqrt => writeln!(out, "  fpu_st(ctx, 0) = std::sqrt(fpu_st(ctx, 0));").unwrap(),
        Mnemonic::Fsin => writeln!(out, "  fpu_st(ctx, 0) = std::sin(fpu_st(ctx, 0));").unwrap(),
        Mnemonic::Fcos => writeln!(out, "  fpu_st(ctx, 0) = std::cos(fpu_st(ctx, 0));").unwrap(),
        Mnemonic::Fpatan => writeln!(out, "  {{ double _x = fpu_pop(ctx); fpu_st(ctx, 0) = std::atan2(fpu_st(ctx, 0), _x); }}").unwrap(),
        Mnemonic::Fcom | Mnemonic::Fcomp | Mnemonic::Fucom | Mnemonic::Fucomp => {
            let pop = matches!(m, Mnemonic::Fcomp | Mnemonic::Fucomp);
            let rhs = if instr.op_count() == 0 {
                "fpu_st(ctx, 1)".into()
            } else if instr.op_count() >= 2 && instr.op1_kind() == OpKind::Register {
                format!("fpu_st(ctx, {})", st_idx(instr.op_register(1)))
            } else if instr.op0_kind() == OpKind::Register {
                format!("fpu_st(ctx, {})", st_idx(instr.op_register(0)))
            } else {
                let ea = mem_ea(instr);
                let bits = mem_size_bits(instr.memory_size());
                if bits == 32 { format!("(double)rdf32(mem, {})", ea) } else { format!("rdf64(mem, {})", ea) }
            };
            writeln!(out, "  fpu_compare_sw(ctx, fpu_st(ctx, 0), {});", rhs).unwrap();
            if pop {
                writeln!(out, "  (void)fpu_pop(ctx);").unwrap();
            }
        }
        Mnemonic::Fcompp | Mnemonic::Fucompp => {
            writeln!(out, "  fpu_compare_sw(ctx, fpu_st(ctx, 0), fpu_st(ctx, 1)); (void)fpu_pop(ctx); (void)fpu_pop(ctx);").unwrap();
        }
        Mnemonic::Ficom | Mnemonic::Ficomp => {
            let ea = mem_ea(instr);
            let bits = mem_size_bits(instr.memory_size());
            let iv = if bits == 16 { format!("(double)(int16_t)rd16(mem, {})", ea) } else { format!("(double)(int32_t)rd32(mem, {})", ea) };
            writeln!(out, "  fpu_compare_sw(ctx, fpu_st(ctx, 0), {});", iv).unwrap();
            if m == Mnemonic::Ficomp {
                writeln!(out, "  (void)fpu_pop(ctx);").unwrap();
            }
        }
        Mnemonic::Fcomi | Mnemonic::Fcomip | Mnemonic::Fucomi | Mnemonic::Fucomip => {
            let pop = matches!(m, Mnemonic::Fcomip | Mnemonic::Fucomip);
            let idx = if instr.op_count() >= 2 { st_idx(instr.op_register(1)) } else { 1 };
            writeln!(out, "  fp_compare_eflags(ctx, fpu_st(ctx, 0), fpu_st(ctx, {}));", idx).unwrap();
            if pop {
                writeln!(out, "  (void)fpu_pop(ctx);").unwrap();
            }
        }
        Mnemonic::Fnstsw | Mnemonic::Fstsw => {
            writeln!(out, "  {}", write_op_int(instr, 0, 16, "fpu_get_sw(ctx)")).unwrap();
        }
        Mnemonic::Fnstcw | Mnemonic::Fstcw => {
            writeln!(out, "  wr16(mem, {}, ctx->fpu_cw);", mem_ea(instr)).unwrap();
        }
        Mnemonic::Fldcw => {
            writeln!(out, "  ctx->fpu_cw = rd16(mem, {});", mem_ea(instr)).unwrap();
        }
        Mnemonic::Emms => {
            writeln!(out, "  ctx->fpu_top = 0;").unwrap();
        }

        // ---------------- SSE / SSE2 Scalar & Packed Float ----------------
        Mnemonic::Movss => {
            if instr.op0_kind() == OpKind::Memory {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  wrf32(mem, {}, ctx->xmm[{}].f32[0]);", mem_ea(instr), s).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                if instr.op1_kind() == OpKind::Memory {
                    writeln!(out, "  ctx->xmm[{}] = XmmReg{{}}; ctx->xmm[{}].f32[0] = rdf32(mem, {});", d, d, mem_ea(instr)).unwrap();
                } else {
                    let s = xmm_idx(instr.op_register(1));
                    writeln!(out, "  ctx->xmm[{}].f32[0] = ctx->xmm[{}].f32[0];", d, s).unwrap();
                }
            }
        }
        Mnemonic::Movsd => {
            // SSE2 movsd (string movsd handled above)
            if instr.op0_kind() == OpKind::Memory {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  wrf64(mem, {}, ctx->xmm[{}].f64[0]);", mem_ea(instr), s).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                if instr.op1_kind() == OpKind::Memory {
                    writeln!(out, "  ctx->xmm[{}] = XmmReg{{}}; ctx->xmm[{}].f64[0] = rdf64(mem, {});", d, d, mem_ea(instr)).unwrap();
                } else {
                    let s = xmm_idx(instr.op_register(1));
                    writeln!(out, "  ctx->xmm[{}].f64[0] = ctx->xmm[{}].f64[0];", d, s).unwrap();
                }
            }
        }
        Mnemonic::Movaps | Mnemonic::Movups | Mnemonic::Movapd | Mnemonic::Movupd | Mnemonic::Movdqa | Mnemonic::Movdqu => {
            if instr.op0_kind() == OpKind::Memory {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  wr128(mem, {}, ctx->xmm[{}]);", mem_ea(instr), s).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  ctx->xmm[{}] = {};", d, s).unwrap();
            }
        }
        Mnemonic::Movlpd | Mnemonic::Movlps => {
            if instr.op0_kind() == OpKind::Memory {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  wr64(mem, {}, ctx->xmm[{}].u64[0]);", mem_ea(instr), s).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                writeln!(out, "  ctx->xmm[{}].u64[0] = rd64(mem, {});", d, mem_ea(instr)).unwrap();
            }
        }
        Mnemonic::Movd => {
            if instr.op0_kind() == OpKind::Register && is_xmm(instr.op_register(0)) {
                let d = xmm_idx(instr.op_register(0));
                let s = read_op_int(instr, 1, 32);
                writeln!(out, "  ctx->xmm[{}] = XmmReg{{}}; ctx->xmm[{}].u32[0] = {};", d, d, s).unwrap();
            } else if instr.op0_kind() == OpKind::Register && is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_op_int(instr, 1, 32);
                writeln!(out, "  ctx->mm[{}].u64 = (uint64_t)(uint32_t)({});", d, s).unwrap();
            } else if instr.op1_kind() == OpKind::Register && is_xmm(instr.op_register(1)) {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  {}", write_op_int(instr, 0, 32, &format!("ctx->xmm[{}].u32[0]", s))).unwrap();
            } else {
                let s = mm_idx(instr.op_register(1));
                writeln!(out, "  {}", write_op_int(instr, 0, 32, &format!("ctx->mm[{}].u32[0]", s))).unwrap();
            }
        }
        Mnemonic::Movq => {
            if instr.op0_kind() == OpKind::Register && is_xmm(instr.op_register(0)) {
                let d = xmm_idx(instr.op_register(0));
                if instr.op1_kind() == OpKind::Memory {
                    writeln!(out, "  ctx->xmm[{}] = XmmReg{{}}; ctx->xmm[{}].u64[0] = rd64(mem, {});", d, d, mem_ea(instr)).unwrap();
                } else {
                    let s = xmm_idx(instr.op_register(1));
                    writeln!(out, "  {{ uint64_t _v = ctx->xmm[{}].u64[0]; ctx->xmm[{}] = XmmReg{{}}; ctx->xmm[{}].u64[0] = _v; }}", s, d, d).unwrap();
                }
            } else if instr.op0_kind() == OpKind::Register && is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  ctx->mm[{}] = {};", d, s).unwrap();
            } else if instr.op1_kind() == OpKind::Register && is_xmm(instr.op_register(1)) {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  wr64(mem, {}, ctx->xmm[{}].u64[0]);", mem_ea(instr), s).unwrap();
            } else {
                let s = mm_idx(instr.op_register(1));
                writeln!(out, "  wr64(mem, {}, ctx->mm[{}].u64);", mem_ea(instr), s).unwrap();
            }
        }
        Mnemonic::Addss | Mnemonic::Subss | Mnemonic::Mulss | Mnemonic::Divss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f32_src(instr, 1);
            let op_ch = match m { Mnemonic::Addss => "+", Mnemonic::Subss => "-", Mnemonic::Mulss => "*", _ => "/" };
            writeln!(out, "  ctx->xmm[{}].f32[0] = ctx->xmm[{}].f32[0] {} ({});", d, d, op_ch, s).unwrap();
        }
        Mnemonic::Sqrtss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f32_src(instr, 1);
            writeln!(out, "  ctx->xmm[{}].f32[0] = std::sqrt({});", d, s).unwrap();
        }
        Mnemonic::Addsd | Mnemonic::Subsd | Mnemonic::Mulsd | Mnemonic::Divsd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f64_src(instr, 1);
            let op_ch = match m { Mnemonic::Addsd => "+", Mnemonic::Subsd => "-", Mnemonic::Mulsd => "*", _ => "/" };
            writeln!(out, "  ctx->xmm[{}].f64[0] = ctx->xmm[{}].f64[0] {} ({});", d, d, op_ch, s).unwrap();
        }
        Mnemonic::Sqrtsd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f64_src(instr, 1);
            writeln!(out, "  ctx->xmm[{}].f64[0] = std::sqrt({});", d, s).unwrap();
        }
        Mnemonic::Addps | Mnemonic::Subps | Mnemonic::Mulps | Mnemonic::Divps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            let op_ch = match m { Mnemonic::Addps => "+", Mnemonic::Subps => "-", Mnemonic::Mulps => "*", _ => "/" };
            writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].f32[_i] = ctx->xmm[{}].f32[_i] {} _s.f32[_i]; }}", s, d, d, op_ch).unwrap();
        }
        Mnemonic::Sqrtps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].f32[_i] = std::sqrt(_s.f32[_i]); }}", s, d).unwrap();
        }
        Mnemonic::Maxps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].f32[_i] = (ctx->xmm[{}].f32[_i] > _s.f32[_i]) ? ctx->xmm[{}].f32[_i] : _s.f32[_i]; }}", s, d, d, d).unwrap();
        }
        Mnemonic::Xorps | Mnemonic::Xorpd | Mnemonic::Andps | Mnemonic::Andpd | Mnemonic::Orps | Mnemonic::Orpd => {
            let d = xmm_idx(instr.op_register(0));
            let op_ch = match m {
                Mnemonic::Xorps | Mnemonic::Xorpd => "^",
                Mnemonic::Andps | Mnemonic::Andpd => "&",
                _ => "|",
            };
            if matches!(m, Mnemonic::Xorps | Mnemonic::Xorpd)
                && instr.op1_kind() == OpKind::Register
                && instr.op0_register() == instr.op1_register()
            {
                writeln!(out, "  ctx->xmm[{}] = XmmReg{{}};", d).unwrap();
            } else {
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].u64[0] {}= _s.u64[0]; ctx->xmm[{}].u64[1] {}= _s.u64[1]; }}", s, d, op_ch, d, op_ch).unwrap();
            }
        }
        Mnemonic::Comiss | Mnemonic::Ucomiss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f32_src(instr, 1);
            writeln!(out, "  fp_compare_eflags(ctx, (double)ctx->xmm[{}].f32[0], (double)({}));", d, s).unwrap();
        }
        Mnemonic::Comisd | Mnemonic::Ucomisd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f64_src(instr, 1);
            writeln!(out, "  fp_compare_eflags(ctx, ctx->xmm[{}].f64[0], {});", d, s).unwrap();
        }
        Mnemonic::Cmpss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f32_src(instr, 1);
            let imm = op_imm_u32(instr, 2) & 7;
            writeln!(out, "  ctx->xmm[{}].u32[0] = sse_cmp_f32(ctx->xmm[{}].f32[0], {}, {}u);", d, d, s, imm).unwrap();
        }
        Mnemonic::Cmpsd => {
            // SSE2 cmpsd (string cmpsd handled above)
            let d = xmm_idx(instr.op_register(0));
            let s = read_f64_src(instr, 1);
            let imm = op_imm_u32(instr, 2) & 7;
            writeln!(out, "  ctx->xmm[{}].u64[0] = sse_cmp_f64(ctx->xmm[{}].f64[0], {}, {}u);", d, d, s, imm).unwrap();
        }
        Mnemonic::Shufps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            let imm = op_imm_u32(instr, 2);
            writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; ctx->xmm[{}].u32[0] = _a.u32[{}]; ctx->xmm[{}].u32[1] = _a.u32[{}]; ctx->xmm[{}].u32[2] = _b.u32[{}]; ctx->xmm[{}].u32[3] = _b.u32[{}]; }}",
                d, s, d, imm & 3, d, (imm >> 2) & 3, d, (imm >> 4) & 3, d, (imm >> 6) & 3).unwrap();
        }
        Mnemonic::Unpcklps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; ctx->xmm[{}].u32[0] = _a.u32[0]; ctx->xmm[{}].u32[1] = _b.u32[0]; ctx->xmm[{}].u32[2] = _a.u32[1]; ctx->xmm[{}].u32[3] = _b.u32[1]; }}",
                d, s, d, d, d, d).unwrap();
        }
        Mnemonic::Punpckhdq => {
            let r0 = instr.op_register(0);
            if r0.is_mm() {
                let d = mm_idx(r0);
                let s = if instr.op1_kind() == OpKind::Memory {
                    format!("rd64(mem, {})", mem_ea(instr))
                } else {
                    format!("ctx->mm[{}].u64", mm_idx(instr.op_register(1)))
                };
                writeln!(out, "  {{ uint64_t _a = ctx->mm[{}].u64, _b = {}; ctx->mm[{}].u64 = (uint64_t)(uint32_t)(_a >> 32) | ((uint64_t)(uint32_t)(_b >> 32) << 32); }}", d, s, d).unwrap();
            } else {
                let d = xmm_idx(r0);
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; ctx->xmm[{}].u32[0] = _a.u32[2]; ctx->xmm[{}].u32[1] = _b.u32[2]; ctx->xmm[{}].u32[2] = _a.u32[3]; ctx->xmm[{}].u32[3] = _b.u32[3]; }}",
                    d, s, d, d, d, d).unwrap();
            }
        }
        Mnemonic::Cvtpi2ps => {
            let d = xmm_idx(instr.op_register(0));
            let s = if instr.op1_kind() == OpKind::Memory {
                format!("rd64(mem, {})", mem_ea(instr))
            } else {
                format!("ctx->mm[{}].u64", mm_idx(instr.op_register(1)))
            };
            writeln!(out, "  {{ uint64_t _m = {}; ctx->xmm[{}].f32[0] = (float)(int32_t)(uint32_t)_m; ctx->xmm[{}].f32[1] = (float)(int32_t)(uint32_t)(_m >> 32); }}", s, d, d).unwrap();
        }

        // ---------------- SSE / SSE2 Conversions ----------------
        Mnemonic::Cvtsi2ss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_op_int(instr, 1, 32);
            writeln!(out, "  ctx->xmm[{}].f32[0] = (float)(int32_t)({});", d, s).unwrap();
        }
        Mnemonic::Cvtsi2sd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_op_int(instr, 1, 32);
            writeln!(out, "  ctx->xmm[{}].f64[0] = (double)(int32_t)({});", d, s).unwrap();
        }
        Mnemonic::Cvttss2si => {
            let s = read_f32_src(instr, 1);
            writeln!(out, "  {{ float _f = {}; int32_t _iv = (std::isnan(_f) || _f < -2147483648.0f || _f >= 2147483648.0f) ? (int32_t)0x80000000u : (int32_t)_f; {} }}",
                s, write_op_int(instr, 0, 32, "(uint32_t)_iv")).unwrap();
        }
        Mnemonic::Cvttsd2si => {
            let s = read_f64_src(instr, 1);
            writeln!(out, "  {{ double _f = {}; int32_t _iv = (std::isnan(_f) || _f < -2147483648.0 || _f >= 2147483648.0) ? (int32_t)0x80000000u : (int32_t)_f; {} }}",
                s, write_op_int(instr, 0, 32, "(uint32_t)_iv")).unwrap();
        }
        Mnemonic::Cvtss2sd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f32_src(instr, 1);
            writeln!(out, "  ctx->xmm[{}].f64[0] = (double)({});", d, s).unwrap();
        }
        Mnemonic::Cvtsd2ss => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_f64_src(instr, 1);
            writeln!(out, "  ctx->xmm[{}].f32[0] = (float)({});", d, s).unwrap();
        }
        Mnemonic::Cvtps2pd => {
            let d = xmm_idx(instr.op_register(0));
            if instr.op1_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                writeln!(out, "  {{ uint32_t _ea = {}; ctx->xmm[{}].f64[0] = (double)rdf32(mem, _ea); ctx->xmm[{}].f64[1] = (double)rdf32(mem, _ea + 4u); }}", ea, d, d).unwrap();
            } else {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  {{ float _f0 = ctx->xmm[{}].f32[0], _f1 = ctx->xmm[{}].f32[1]; ctx->xmm[{}].f64[0] = (double)_f0; ctx->xmm[{}].f64[1] = (double)_f1; }}", s, s, d, d).unwrap();
            }
        }
        Mnemonic::Cvtpd2ps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].f32[0] = (float)_s.f64[0]; ctx->xmm[{}].f32[1] = (float)_s.f64[1]; ctx->xmm[{}].u64[1] = 0; }}", s, d, d, d).unwrap();
        }
        Mnemonic::Cvtdq2ps => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].f32[_i] = (float)_s.i32[_i]; }}", s, d).unwrap();
        }
        Mnemonic::Cvtdq2pd => {
            let d = xmm_idx(instr.op_register(0));
            if instr.op1_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                writeln!(out, "  {{ uint32_t _ea = {}; ctx->xmm[{}].f64[0] = (double)(int32_t)rd32(mem, _ea); ctx->xmm[{}].f64[1] = (double)(int32_t)rd32(mem, _ea + 4u); }}", ea, d, d).unwrap();
            } else {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  {{ int32_t _a = ctx->xmm[{}].i32[0], _b = ctx->xmm[{}].i32[1]; ctx->xmm[{}].f64[0] = (double)_a; ctx->xmm[{}].f64[1] = (double)_b; }}", s, s, d, d).unwrap();
            }
        }
        Mnemonic::Cvttps2dq => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 4; ++_i) {{ float _f = _s.f32[_i]; ctx->xmm[{}].i32[_i] = (std::isnan(_f) || _f < -2147483648.0f || _f >= 2147483648.0f) ? (int32_t)0x80000000u : (int32_t)_f; }} }}", s, d).unwrap();
        }
        Mnemonic::Cvtps2pi => {
            let d = mm_idx(instr.op_register(0));
            if instr.op1_kind() == OpKind::Memory {
                let ea = mem_ea(instr);
                writeln!(out, "  {{ uint32_t _ea = {}; ctx->mm[{}].i32[0] = (int32_t)std::nearbyintf(rdf32(mem, _ea)); ctx->mm[{}].i32[1] = (int32_t)std::nearbyintf(rdf32(mem, _ea + 4u)); }}", ea, d, d).unwrap();
            } else {
                let s = xmm_idx(instr.op_register(1));
                writeln!(out, "  ctx->mm[{}].i32[0] = (int32_t)std::nearbyintf(ctx->xmm[{}].f32[0]); ctx->mm[{}].i32[1] = (int32_t)std::nearbyintf(ctx->xmm[{}].f32[1]);", d, s, d, s).unwrap();
            }
        }

        // ---------------- MMX / SSE2 Integer SIMD ----------------
        Mnemonic::Pxor | Mnemonic::Pand | Mnemonic::Por => {
            let op_ch = match m { Mnemonic::Pxor => "^", Mnemonic::Pand => "&", _ => "|" };
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  ctx->mm[{}].u64 {}= ({}).u64;", d, op_ch, s).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].u64[0] {}= _s.u64[0]; ctx->xmm[{}].u64[1] {}= _s.u64[1]; }}", s, d, op_ch, d, op_ch).unwrap();
            }
        }
        Mnemonic::Paddw | Mnemonic::Paddd | Mnemonic::Paddq | Mnemonic::Psubb | Mnemonic::Psubd => {
            let is_sub = matches!(m, Mnemonic::Psubb | Mnemonic::Psubd);
            let op_ch = if is_sub { "-" } else { "+" };
            let (field, mm_n, xmm_n) = match m {
                Mnemonic::Psubb => ("u8", 8, 16),
                Mnemonic::Paddw => ("u16", 4, 8),
                Mnemonic::Paddd | Mnemonic::Psubd => ("u32", 2, 4),
                _ => ("u64", 1, 2),
            };
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                if mm_n == 1 {
                    writeln!(out, "  ctx->mm[{}].u64 {}= ({}).u64;", d, op_ch, s).unwrap();
                } else {
                    writeln!(out, "  {{ MmReg _s = {}; for (int _i = 0; _i < {}; ++_i) ctx->mm[{}].{}[_i] {}= _s.{}[_i]; }}", s, mm_n, d, field, op_ch, field).unwrap();
                }
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < {}; ++_i) ctx->xmm[{}].{}[_i] {}= _s.{}[_i]; }}", s, xmm_n, d, field, op_ch, field).unwrap();
            }
        }
        Mnemonic::Paddsw | Mnemonic::Psubsw => {
            let op_ch = if m == Mnemonic::Paddsw { "+" } else { "-" };
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->mm[{}].i16[_i] = sat_i16((int32_t)ctx->mm[{}].i16[_i] {} (int32_t)_s.i16[_i]); }}", s, d, d, op_ch).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 8; ++_i) ctx->xmm[{}].i16[_i] = sat_i16((int32_t)ctx->xmm[{}].i16[_i] {} (int32_t)_s.i16[_i]); }}", s, d, d, op_ch).unwrap();
            }
        }
        Mnemonic::Paddusb => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _s = {}; for (int _i = 0; _i < 8; ++_i) ctx->mm[{}].u8[_i] = sat_u8((int32_t)ctx->mm[{}].u8[_i] + (int32_t)_s.u8[_i]); }}", s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 16; ++_i) ctx->xmm[{}].u8[_i] = sat_u8((int32_t)ctx->xmm[{}].u8[_i] + (int32_t)_s.u8[_i]); }}", s, d, d).unwrap();
            }
        }
        Mnemonic::Pavgb => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _s = {}; for (int _i = 0; _i < 8; ++_i) ctx->mm[{}].u8[_i] = (uint8_t)(((uint32_t)ctx->mm[{}].u8[_i] + (uint32_t)_s.u8[_i] + 1u) >> 1); }}", s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 16; ++_i) ctx->xmm[{}].u8[_i] = (uint8_t)(((uint32_t)ctx->xmm[{}].u8[_i] + (uint32_t)_s.u8[_i] + 1u) >> 1); }}", s, d, d).unwrap();
            }
        }
        Mnemonic::Pmulhw => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _s = {}; for (int _i = 0; _i < 4; ++_i) ctx->mm[{}].i16[_i] = (int16_t)(((int32_t)ctx->mm[{}].i16[_i] * (int32_t)_s.i16[_i]) >> 16); }}", s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _s = {}; for (int _i = 0; _i < 8; ++_i) ctx->xmm[{}].i16[_i] = (int16_t)(((int32_t)ctx->xmm[{}].i16[_i] * (int32_t)_s.i16[_i]) >> 16); }}", s, d, d).unwrap();
            }
        }
        Mnemonic::Pmaddwd => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _a = ctx->mm[{}], _b = {}; for (int _i = 0; _i < 2; ++_i) ctx->mm[{}].i32[_i] = (int32_t)_a.i16[2*_i]*(int32_t)_b.i16[2*_i] + (int32_t)_a.i16[2*_i+1]*(int32_t)_b.i16[2*_i+1]; }}", d, s, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].i32[_i] = (int32_t)_a.i16[2*_i]*(int32_t)_b.i16[2*_i] + (int32_t)_a.i16[2*_i+1]*(int32_t)_b.i16[2*_i+1]; }}", d, s, d).unwrap();
            }
        }
        Mnemonic::Packuswb => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _a = ctx->mm[{}], _b = {}; for (int _i = 0; _i < 4; ++_i) {{ ctx->mm[{}].u8[_i] = sat_u8(_a.i16[_i]); ctx->mm[{}].u8[_i+4] = sat_u8(_b.i16[_i]); }} }}", d, s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; for (int _i = 0; _i < 8; ++_i) {{ ctx->xmm[{}].u8[_i] = sat_u8(_a.i16[_i]); ctx->xmm[{}].u8[_i+8] = sat_u8(_b.i16[_i]); }} }}", d, s, d, d).unwrap();
            }
        }
        Mnemonic::Packssdw => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _a = ctx->mm[{}], _b = {}; for (int _i = 0; _i < 2; ++_i) {{ ctx->mm[{}].i16[_i] = sat_i16(_a.i32[_i]); ctx->mm[{}].i16[_i+2] = sat_i16(_b.i32[_i]); }} }}", d, s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; for (int _i = 0; _i < 4; ++_i) {{ ctx->xmm[{}].i16[_i] = sat_i16(_a.i32[_i]); ctx->xmm[{}].i16[_i+4] = sat_i16(_b.i32[_i]); }} }}", d, s, d, d).unwrap();
            }
        }
        Mnemonic::Punpcklbw => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _a = ctx->mm[{}], _b = {}; for (int _i = 0; _i < 4; ++_i) {{ ctx->mm[{}].u8[2*_i] = _a.u8[_i]; ctx->mm[{}].u8[2*_i+1] = _b.u8[_i]; }} }}", d, s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; for (int _i = 0; _i < 8; ++_i) {{ ctx->xmm[{}].u8[2*_i] = _a.u8[_i]; ctx->xmm[{}].u8[2*_i+1] = _b.u8[_i]; }} }}", d, s, d, d).unwrap();
            }
        }
        Mnemonic::Punpckhbw => {
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                let s = read_mm_src(instr, 1);
                writeln!(out, "  {{ MmReg _a = ctx->mm[{}], _b = {}; for (int _i = 0; _i < 4; ++_i) {{ ctx->mm[{}].u8[2*_i] = _a.u8[_i+4]; ctx->mm[{}].u8[2*_i+1] = _b.u8[_i+4]; }} }}", d, s, d, d).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                let s = read_xmm_src(instr, 1);
                writeln!(out, "  {{ XmmReg _a = ctx->xmm[{}], _b = {}; for (int _i = 0; _i < 8; ++_i) {{ ctx->xmm[{}].u8[2*_i] = _a.u8[_i+8]; ctx->xmm[{}].u8[2*_i+1] = _b.u8[_i+8]; }} }}", d, s, d, d).unwrap();
            }
        }
        Mnemonic::Pshufw => {
            let d = mm_idx(instr.op_register(0));
            let s = read_mm_src(instr, 1);
            let imm = op_imm_u32(instr, 2);
            writeln!(out, "  {{ MmReg _s = {}; ctx->mm[{}].u16[0] = _s.u16[{}]; ctx->mm[{}].u16[1] = _s.u16[{}]; ctx->mm[{}].u16[2] = _s.u16[{}]; ctx->mm[{}].u16[3] = _s.u16[{}]; }}",
                s, d, imm & 3, d, (imm >> 2) & 3, d, (imm >> 4) & 3, d, (imm >> 6) & 3).unwrap();
        }
        Mnemonic::Pshufd => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            let imm = op_imm_u32(instr, 2);
            writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].u32[0] = _s.u32[{}]; ctx->xmm[{}].u32[1] = _s.u32[{}]; ctx->xmm[{}].u32[2] = _s.u32[{}]; ctx->xmm[{}].u32[3] = _s.u32[{}]; }}",
                s, d, imm & 3, d, (imm >> 2) & 3, d, (imm >> 4) & 3, d, (imm >> 6) & 3).unwrap();
        }
        Mnemonic::Pshuflw => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            let imm = op_imm_u32(instr, 2);
            writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].u16[0] = _s.u16[{}]; ctx->xmm[{}].u16[1] = _s.u16[{}]; ctx->xmm[{}].u16[2] = _s.u16[{}]; ctx->xmm[{}].u16[3] = _s.u16[{}]; ctx->xmm[{}].u64[1] = _s.u64[1]; }}",
                s, d, imm & 3, d, (imm >> 2) & 3, d, (imm >> 4) & 3, d, (imm >> 6) & 3, d).unwrap();
        }
        Mnemonic::Pshufhw => {
            let d = xmm_idx(instr.op_register(0));
            let s = read_xmm_src(instr, 1);
            let imm = op_imm_u32(instr, 2);
            writeln!(out, "  {{ XmmReg _s = {}; ctx->xmm[{}].u64[0] = _s.u64[0]; ctx->xmm[{}].u16[4] = _s.u16[{}]; ctx->xmm[{}].u16[5] = _s.u16[{}]; ctx->xmm[{}].u16[6] = _s.u16[{}]; ctx->xmm[{}].u16[7] = _s.u16[{}]; }}",
                s, d, d, 4 + (imm & 3), d, 4 + ((imm >> 2) & 3), d, 4 + ((imm >> 4) & 3), d, 4 + ((imm >> 6) & 3)).unwrap();
        }
        Mnemonic::Pinsrw => {
            let imm = op_imm_u32(instr, 2);
            let v = read_op_int(instr, 1, 16);
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                writeln!(out, "  ctx->mm[{}].u16[{}] = (uint16_t)({});", d, imm & 3, v).unwrap();
            } else {
                let d = xmm_idx(instr.op_register(0));
                writeln!(out, "  ctx->xmm[{}].u16[{}] = (uint16_t)({});", d, imm & 7, v).unwrap();
            }
        }
        Mnemonic::Psraw | Mnemonic::Psrad | Mnemonic::Psrlw | Mnemonic::Psrlq => {
            let cnt_expr = match instr.op1_kind() {
                OpKind::Immediate8 => format!("{}u", instr.immediate8()),
                OpKind::Register if is_mm(instr.op_register(1)) => format!("ctx->mm[{}].u64", mm_idx(instr.op_register(1))),
                OpKind::Register if is_xmm(instr.op_register(1)) => format!("ctx->xmm[{}].u64[0]", xmm_idx(instr.op_register(1))),
                OpKind::Memory => format!("rd64(mem, {})", mem_ea(instr)),
                _ => "0u".into(),
            };
            if is_mm(instr.op_register(0)) {
                let d = mm_idx(instr.op_register(0));
                match m {
                    Mnemonic::Psraw => writeln!(out, "  {{ uint64_t _c = {}; int _s = (_c > 15) ? 15 : (int)_c; for (int _i = 0; _i < 4; ++_i) ctx->mm[{}].i16[_i] >>= _s; }}", cnt_expr, d).unwrap(),
                    Mnemonic::Psrad => writeln!(out, "  {{ uint64_t _c = {}; int _s = (_c > 31) ? 31 : (int)_c; for (int _i = 0; _i < 2; ++_i) ctx->mm[{}].i32[_i] >>= _s; }}", cnt_expr, d).unwrap(),
                    Mnemonic::Psrlw => writeln!(out, "  {{ uint64_t _c = {}; for (int _i = 0; _i < 4; ++_i) ctx->mm[{}].u16[_i] = (_c >= 16) ? 0u : (ctx->mm[{}].u16[_i] >> _c); }}", cnt_expr, d, d).unwrap(),
                    Mnemonic::Psrlq => writeln!(out, "  {{ uint64_t _c = {}; ctx->mm[{}].u64 = (_c >= 64) ? 0ull : (ctx->mm[{}].u64 >> _c); }}", cnt_expr, d, d).unwrap(),
                    _ => {}
                }
            } else {
                let d = xmm_idx(instr.op_register(0));
                match m {
                    Mnemonic::Psraw => writeln!(out, "  {{ uint64_t _c = {}; int _s = (_c > 15) ? 15 : (int)_c; for (int _i = 0; _i < 8; ++_i) ctx->xmm[{}].i16[_i] >>= _s; }}", cnt_expr, d).unwrap(),
                    Mnemonic::Psrad => writeln!(out, "  {{ uint64_t _c = {}; int _s = (_c > 31) ? 31 : (int)_c; for (int _i = 0; _i < 4; ++_i) ctx->xmm[{}].i32[_i] >>= _s; }}", cnt_expr, d).unwrap(),
                    Mnemonic::Psrlw => writeln!(out, "  {{ uint64_t _c = {}; for (int _i = 0; _i < 8; ++_i) ctx->xmm[{}].u16[_i] = (_c >= 16) ? 0u : (ctx->xmm[{}].u16[_i] >> _c); }}", cnt_expr, d, d).unwrap(),
                    Mnemonic::Psrlq => writeln!(out, "  {{ uint64_t _c = {}; for (int _i = 0; _i < 2; ++_i) ctx->xmm[{}].u64[_i] = (_c >= 64) ? 0ull : (ctx->xmm[{}].u64[_i] >> _c); }}", cnt_expr, d, d).unwrap(),
                    _ => {}
                }
            }
        }

        _ => {
            let key = format!("{:?}", m);
            *unhandled.entry(key).or_insert(0) += 1;
            writeln!(out, "  /* UNHANDLED @ 0x{:08x}: {} */", va, instr).unwrap();
        }
    }
}

fn write_if_changed(path: &Path, content: &str) -> Result<bool, String> {
    if let Ok(existing) = fs::read_to_string(path) {
        if existing == content {
            return Ok(false);
        }
    }
    fs::write(path, content).map_err(|e| e.to_string())?;
    Ok(true)
}

/// Functions the runtime hooks (register_guest_hook) although the game calls them directly: every call and jump to one
/// goes through dispatch, so the hook sees it. They are still lifted and registered as usual.
const HOOKED_FUNCS: &[u32] = &[
    0x0043ad90, // scene colour blend; the "Disable Gradient" setting (runtime/src/mods/mods.cpp)
    0x0045b4a0, // applies a 30/60 fps request; the "60 FPS Cutscenes" setting
    0x00424b50, // gauge draw; the "Easier Mashing" setting catches the mash prompt's call
    0x00447850, // builds the tone map screen quad; the runtime makes it reach the right and bottom edges
    0x0051a6e0, // tells the default options whether to invert the camera; the runtime answers "do not invert"
    0x004a89c0, // timing prompt update; the "Quick Time Events" setting lets an early press count
    0x00c4d240, // projects a 3D point onto the 1280x720 UI; the runtime undoes the UI's ultrawide squeeze for sprites that follow one
    0x00407bd0, // makes the rows of the Graphics options; the runtime leaves the HDR row out
    0x00407760, // sets up one of those rows; Vsync takes the place of HDR
    0x00514160, // sound update; two jobs of the same frame call it, the runtime lets one through at a time
    0x00554680, // copies the camera to the sound listener; the runtime skips the copy that runs beside the game update
    0x004a8bc0, // mash gauge update; "Quick Time Events: Automatic" presses the gauge's button for the player
    0x009cd070, // fill of a torture attack's gauge; "Quick Time Events: Automatic" presses or moves the stick for the player
    0x009d4260, // takes damage off the player; "God Mode" skips it
    0x00c54b40, // 60 fps frame limiter; the runtime carries the time its float deadline rounds off
    0x00c54340, // 30 fps frame limiter; same
    0x0054e0c0, // asks if a cutscene track is prepared ahead of its frame; the runtime says yes for the streamed ones
    0x00caf139, // waits for a sound stream to stop before it is freed; the runtime sleeps 1 ms per pass, not 10
    0x004ba2a0, // reads a motion's rotation at a frame; the runtime takes the shake out of a cutscene played at 60 fps
    0x005359b0, // starts another cutscene; the runtime skips one that a cutscene played at 60 fps asks for on a frame 30 fps never reaches
];

pub fn lift_all(pe: &PeImage, analysis: &AnalysisResult, out_dir: &Path, num_shards: usize) -> Result<(), String> {
    fs::create_dir_all(out_dir).map_err(|e| format!("Failed to create {}: {}", out_dir.display(), e))?;

    let all_funcs: BTreeSet<u32> = analysis.functions.keys().copied().collect();
    // what may be called by name; the rest goes through dispatch
    let direct_funcs: BTreeSet<u32> = all_funcs.iter().copied().filter(|va| !HOOKED_FUNCS.contains(va)).collect();
    let mut unhandled: BTreeMap<String, usize> = BTreeMap::new();

    // 1. Emit recomp_decls.h
    let mut decls = String::with_capacity(all_funcs.len() * 44);
    decls.push_str("#pragma once\n#include \"scarborough/cpu.h\"\nnamespace scarborough {\n");
    for &fva in &all_funcs {
        writeln!(decls, "void sub_{:08x}(CpuCtx* __restrict ctx);", fva).unwrap();
    }
    decls.push_str("} // namespace scarborough\n");
    write_if_changed(&out_dir.join("recomp_decls.h"), &decls)?;

    // 2. Partition functions deterministically across shards for fast incremental rebuilds
    let mut shard_funcs: Vec<Vec<u32>> = vec![Vec::new(); num_shards];
    for &fva in analysis.functions.keys() {
        let s = ((fva >> 4) as usize) % num_shards;
        shard_funcs[s].push(fva);
    }

    // 3. Emit each shard
    for (shard_idx, funcs) in shard_funcs.iter().enumerate() {
        let mut src = String::with_capacity(2 * 1024 * 1024);
        src.push_str("#include \"scarborough/cpu.h\"\n");
        src.push_str("#include \"scarborough/dispatch.h\"\n");
        src.push_str("#include \"recomp_decls.h\"\n\n");
        src.push_str("namespace scarborough {\n\n");

        for &fva in funcs {
            let fi = &analysis.functions[&fva];

            // Collect intra-function label targets
            let mut labels: BTreeSet<u32> = BTreeSet::new();
            let first_va = fi.instructions.keys().next().copied().unwrap_or(fva);
            if first_va != fva && fi.instructions.contains_key(&fva) {
                labels.insert(fva);
            }
            for (&iva, instr) in &fi.instructions {
                match instr.flow_control() {
                    iced_x86::FlowControl::ConditionalBranch | iced_x86::FlowControl::UnconditionalBranch => {
                        if !fi.tail_calls.contains_key(&iva) {
                            let tgt = instr.near_branch32();
                            if fi.instructions.contains_key(&tgt) {
                                labels.insert(tgt);
                            }
                        }
                    }
                    _ => {}
                }
                let falls_through = !matches!(
                    instr.flow_control(),
                    iced_x86::FlowControl::Return
                        | iced_x86::FlowControl::UnconditionalBranch
                        | iced_x86::FlowControl::IndirectBranch
                        | iced_x86::FlowControl::Exception
                ) && instr.mnemonic() != Mnemonic::Int3;
                if falls_through {
                    let next_va = instr.next_ip32();
                    let next_in_map = fi.instructions.range((iva + 1)..).next().map(|(&k, _)| k);
                    if next_in_map != Some(next_va) && fi.instructions.contains_key(&next_va) {
                        labels.insert(next_va);
                    }
                }
            }
            for jt in fi.jump_tables.values() {
                for &t in &jt.targets {
                    if fi.instructions.contains_key(&t) {
                        labels.insert(t);
                    }
                }
            }

            writeln!(src, "void sub_{:08x}(CpuCtx* __restrict ctx) {{", fva).unwrap();
            writeln!(src, "  uint8_t* __restrict mem = ctx->mem; (void)mem;").unwrap();

            // Emit instructions in ascending VA order; notice that entry_va may NOT be the lowest VA
            // if the function has a backward jump into a lower address block!
            if first_va != fva && fi.instructions.contains_key(&fva) {
                writeln!(src, "  goto L_{:08x};", fva).unwrap();
            }

            let mut prev_end: Option<u32> = None;
            for (&iva, instr) in &fi.instructions {
                // If there was a non-contiguous gap from previous non-terminating instruction,
                // insert a goto to keep exact fallthrough!
                if let Some(pend) = prev_end {
                    if pend != iva && fi.instructions.contains_key(&pend) {
                        // Actually labels must contain pend if we jump to it; handled below!
                    }
                }
                if labels.contains(&iva) {
                    writeln!(src, "L_{:08x}:", iva).unwrap();
                }
                lift_instr(instr, fi, &direct_funcs, pe, &mut src, &mut unhandled);
                let next_va = instr.next_ip32();
                // Check if fallthrough goes to a non-adjacent VA (if next_va is earlier or skipped)
                let falls_through = !matches!(
                    instr.flow_control(),
                    iced_x86::FlowControl::Return
                        | iced_x86::FlowControl::UnconditionalBranch
                        | iced_x86::FlowControl::IndirectBranch
                        | iced_x86::FlowControl::Exception
                ) && instr.mnemonic() != Mnemonic::Int3;
                if falls_through {
                    // Check if the next key in BTreeMap is actually next_va
                    let next_in_map = fi.instructions.range((iva + 1)..).next().map(|(&k, _)| k);
                    if next_in_map != Some(next_va) {
                        if fi.instructions.contains_key(&next_va) {
                            writeln!(src, "  goto L_{:08x};", next_va).unwrap();
                        } else if direct_funcs.contains(&next_va) {
                            writeln!(src, "  sub_{:08x}(ctx); return;", next_va).unwrap();
                        } else if all_funcs.contains(&next_va) {
                            writeln!(src, "  dispatch_tail(ctx, 0x{:08x}u); return;", next_va).unwrap();
                        }
                    }
                }
                prev_end = Some(next_va);
            }

            writeln!(src, "}}\n").unwrap();
        }

        src.push_str("} // namespace scarborough\n");
        let fname = format!("recomp_{:03}.cpp", shard_idx);
        write_if_changed(&out_dir.join(fname), &src)?;
    }

    // 4. Emit func_table.cpp
    let mut ft = String::with_capacity(all_funcs.len() * 48);
    ft.push_str("#include \"scarborough/dispatch.h\"\n#include \"recomp_decls.h\"\n\n");
    ft.push_str("namespace scarborough {\n\n");
    ft.push_str("struct FuncTableEntry { uint32_t va; GuestFunc fn; };\n");
    ft.push_str("static const FuncTableEntry kGuestFuncs[] = {\n");
    for &fva in &all_funcs {
        writeln!(ft, "  {{ 0x{:08x}u, &sub_{:08x} }},", fva, fva).unwrap();
    }
    ft.push_str("};\n\nvoid register_all_guest_functions() {\n");
    ft.push_str("  for (const auto& e : kGuestFuncs) {\n");
    ft.push_str("    register_guest_function(e.va, e.fn);\n");
    ft.push_str("  }\n}\n\n} // namespace scarborough\n");
    write_if_changed(&out_dir.join("func_table.cpp"), &ft)?;

    // 5. Emit iat_table.cpp
    let mut it = String::with_capacity(pe.iat.len() * 80);
    it.push_str("#include \"scarborough/iat.h\"\n\nnamespace scarborough {\n\n");
    it.push_str("static const IatSlotInfo kIatSlots[] = {\n");
    for imp in pe.iat.values() {
        let name_lit = match &imp.name {
            Some(n) => format!("\"{}\"", n.replace('\\', "\\\\").replace('"', "\\\"")),
            None => "nullptr".into(),
        };
        writeln!(
            it,
            "  {{ 0x{:08x}u, \"{}\", {}, {}u }},",
            imp.iat_va,
            imp.dll,
            name_lit,
            imp.ordinal.unwrap_or(0)
        )
        .unwrap();
    }
    it.push_str("};\n\nconst IatSlotInfo* get_iat_slots(size_t* out_count) {\n");
    it.push_str("  if (out_count) *out_count = sizeof(kIatSlots) / sizeof(kIatSlots[0]);\n");
    it.push_str("  return kIatSlots;\n}\n\n} // namespace scarborough\n");
    write_if_changed(&out_dir.join("iat_table.cpp"), &it)?;

    // 6. Emit CMake fragment listing generated sources
    let mut cm = String::new();
    cm.push_str("set(SCARBOROUGH_GENERATED_SOURCES\n");
    cm.push_str("  \"${CMAKE_CURRENT_LIST_DIR}/func_table.cpp\"\n");
    cm.push_str("  \"${CMAKE_CURRENT_LIST_DIR}/iat_table.cpp\"\n");
    for i in 0..num_shards {
        writeln!(cm, "  \"${{CMAKE_CURRENT_LIST_DIR}}/recomp_{:03}.cpp\"", i).unwrap();
    }
    cm.push_str(")\n");
    write_if_changed(&out_dir.join("sources.cmake"), &cm)?;

    if !unhandled.is_empty() {
        println!("\n=== UNHANDLED MNEMONICS ({}) ===", unhandled.len());
        for (k, v) in &unhandled {
            println!("  {:24} {}", k, v);
        }
    } else {
        println!("\n=== 100.00% LIFTED: 0 UNHANDLED INSTRUCTIONS! ===");
    }

    Ok(())
}
