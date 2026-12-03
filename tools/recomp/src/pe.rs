#![allow(dead_code)]

use std::collections::BTreeMap;

#[derive(Debug, Clone)]
pub struct Section {
    pub name: String,
    pub virtual_address: u32,
    pub virtual_size: u32,
    pub raw_ptr: u32,
    pub raw_size: u32,
    pub characteristics: u32,
}

#[derive(Debug, Clone)]
pub struct ImportEntry {
    pub iat_va: u32,
    pub dll: String,
    pub name: Option<String>,
    pub ordinal: Option<u16>,
}

impl ImportEntry {
    pub fn display_name(&self) -> String {
        match &self.name {
            Some(n) => format!("{}!{}", self.dll, n),
            None => format!("{}!Ord({})", self.dll, self.ordinal.unwrap_or(0)),
        }
    }
}

pub struct PeImage {
    pub raw: Vec<u8>,
    pub image_base: u32,
    pub size_of_image: u32,
    pub entry_point_va: u32,
    pub sections: Vec<Section>,
    pub text_va: u32,
    pub text_end: u32,
    pub iat: BTreeMap<u32, ImportEntry>,
    pub seh_handlers: Vec<u32>,
}

impl PeImage {
    pub fn parse(raw: Vec<u8>) -> Result<Self, String> {
        if raw.len() < 0x100 || &raw[0..2] != b"MZ" {
            return Err("Not a valid MZ/PE file".into());
        }
        let pe_off = u32::from_le_bytes(raw[0x3C..0x40].try_into().unwrap()) as usize;
        if &raw[pe_off..pe_off + 4] != b"PE\0\0" {
            return Err("Missing PE signature".into());
        }
        let machine = u16::from_le_bytes(raw[pe_off + 4..pe_off + 6].try_into().unwrap());
        if machine != 0x014C {
            return Err(format!("Unsupported machine type: 0x{:04x} (expected i386)", machine));
        }
        let num_sections = u16::from_le_bytes(raw[pe_off + 6..pe_off + 8].try_into().unwrap()) as usize;
        let opt_size = u16::from_le_bytes(raw[pe_off + 20..pe_off + 22].try_into().unwrap()) as usize;

        let opt_off = pe_off + 24;
        let magic = u16::from_le_bytes(raw[opt_off..opt_off + 2].try_into().unwrap());
        if magic != 0x010B {
            return Err(format!("Unsupported optional header magic: 0x{:04x}", magic));
        }
        let ep_rva = u32::from_le_bytes(raw[opt_off + 16..opt_off + 20].try_into().unwrap());
        let image_base = u32::from_le_bytes(raw[opt_off + 28..opt_off + 32].try_into().unwrap());
        let size_of_image = u32::from_le_bytes(raw[opt_off + 56..opt_off + 60].try_into().unwrap());

        let dd_off = opt_off + 96;
        let import_rva = u32::from_le_bytes(raw[dd_off + 8..dd_off + 12].try_into().unwrap());
        let load_cfg_rva = u32::from_le_bytes(raw[dd_off + 80..dd_off + 84].try_into().unwrap());

        let sec_off = opt_off + opt_size;
        let mut sections = Vec::with_capacity(num_sections);
        let mut text_va = 0u32;
        let mut text_end = 0u32;

        for i in 0..num_sections {
            let s = &raw[sec_off + i * 40..sec_off + (i + 1) * 40];
            let name_end = s[..8].iter().position(|&b| b == 0).unwrap_or(8);
            let name = String::from_utf8_lossy(&s[..name_end]).to_string();
            let virtual_size = u32::from_le_bytes(s[8..12].try_into().unwrap());
            let virtual_address = u32::from_le_bytes(s[12..16].try_into().unwrap());
            let raw_size = u32::from_le_bytes(s[16..20].try_into().unwrap());
            let raw_ptr = u32::from_le_bytes(s[20..24].try_into().unwrap());
            let characteristics = u32::from_le_bytes(s[36..40].try_into().unwrap());
            if name == ".text" {
                text_va = image_base + virtual_address;
                text_end = text_va + virtual_size.min(raw_size);
            }
            sections.push(Section {
                name,
                virtual_address,
                virtual_size,
                raw_ptr,
                raw_size,
                characteristics,
            });
        }

        let mut img = PeImage {
            raw,
            image_base,
            size_of_image,
            entry_point_va: image_base + ep_rva,
            sections,
            text_va,
            text_end,
            iat: BTreeMap::new(),
            seh_handlers: Vec::new(),
        };

        // Parse imports
        if import_rva != 0 {
            let mut desc_va = image_base + import_rva;
            loop {
                let orig_first = img.read_u32(desc_va).unwrap_or(0);
                let name_rva = img.read_u32(desc_va + 12).unwrap_or(0);
                let first_thunk = img.read_u32(desc_va + 16).unwrap_or(0);
                if name_rva == 0 && first_thunk == 0 {
                    break;
                }
                let dll = img.read_cstr(image_base + name_rva).unwrap_or_default();
                let lookup_rva = if orig_first != 0 { orig_first } else { first_thunk };
                let mut idx = 0u32;
                loop {
                    let thunk_val = img.read_u32(image_base + lookup_rva + idx * 4).unwrap_or(0);
                    if thunk_val == 0 {
                        break;
                    }
                    let iat_va = image_base + first_thunk + idx * 4;
                    let (name, ordinal) = if (thunk_val & 0x8000_0000) != 0 {
                        (None, Some((thunk_val & 0xFFFF) as u16))
                    } else {
                        let fname = img.read_cstr(image_base + thunk_val + 2).unwrap_or_default();
                        (Some(fname), None)
                    };
                    img.iat.insert(
                        iat_va,
                        ImportEntry {
                            iat_va,
                            dll: dll.clone(),
                            name,
                            ordinal,
                        },
                    );
                    idx += 1;
                }
                desc_va += 20;
            }
        }

        // Parse LoadConfig SafeSEH table
        if load_cfg_rva != 0 {
            let lc_va = image_base + load_cfg_rva;
            let seh_table_va = img.read_u32(lc_va + 64).unwrap_or(0);
            let seh_count = img.read_u32(lc_va + 68).unwrap_or(0);
            if seh_table_va != 0 && seh_count < 10000 {
                for i in 0..seh_count {
                    if let Some(rva) = img.read_u32(seh_table_va + i * 4) {
                        img.seh_handlers.push(image_base + rva);
                    }
                }
            }
        }

        Ok(img)
    }

    pub fn va_to_file_offset(&self, va: u32) -> Option<usize> {
        if va < self.image_base {
            return None;
        }
        let rva = va - self.image_base;
        for s in &self.sections {
            if rva >= s.virtual_address && rva < s.virtual_address + s.raw_size {
                let off = (s.raw_ptr + (rva - s.virtual_address)) as usize;
                if off < self.raw.len() {
                    return Some(off);
                }
            }
        }
        None
    }

    pub fn read_u8(&self, va: u32) -> Option<u8> {
        let off = self.va_to_file_offset(va)?;
        self.raw.get(off).copied()
    }

    pub fn read_u32(&self, va: u32) -> Option<u32> {
        let off = self.va_to_file_offset(va)?;
        if off + 4 <= self.raw.len() {
            Some(u32::from_le_bytes(self.raw[off..off + 4].try_into().unwrap()))
        } else {
            None
        }
    }

    pub fn read_cstr(&self, va: u32) -> Option<String> {
        let off = self.va_to_file_offset(va)?;
        let end = self.raw[off..].iter().position(|&b| b == 0)?;
        Some(String::from_utf8_lossy(&self.raw[off..off + end]).to_string())
    }

    pub fn is_in_text(&self, va: u32) -> bool {
        va >= self.text_va && va < self.text_end
    }

    pub fn text_bytes(&self) -> &[u8] {
        let off = self.va_to_file_offset(self.text_va).unwrap();
        let len = (self.text_end - self.text_va) as usize;
        &self.raw[off..off + len]
    }
}
