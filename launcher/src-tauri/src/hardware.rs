//! Real hardware and driver information of this machine (DXGI adapters, registry, memory status).

use serde_json::{json, Value};

#[cfg(windows)]
pub fn collect() -> Value {
    use winreg::enums::*;
    use winreg::RegKey;

    let hklm = RegKey::predef(HKEY_LOCAL_MACHINE);

    let cpu_name = hklm
        .open_subkey(r"HARDWARE\DESCRIPTION\System\CentralProcessor\0")
        .and_then(|k| k.get_value::<String, _>("ProcessorNameString"))
        .map(|s| s.trim().to_string())
        .ok();
    let logical = std::thread::available_parallelism().map(|n| n.get()).ok();

    let os = hklm.open_subkey(r"SOFTWARE\Microsoft\Windows NT\CurrentVersion").ok().map(|k| {
        let get = |n: &str| k.get_value::<String, _>(n).ok();
        let build = get("CurrentBuild");
        let ubr = k.get_value::<u32, _>("UBR").ok();
        json!({
            "name": get("ProductName"),
            "displayVersion": get("DisplayVersion"),
            "build": match (build, ubr) { (Some(b), Some(u)) => Some(format!("{b}.{u}")), (b, _) => b },
        })
    });

    let memory = {
        use windows::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
        let mut st = MEMORYSTATUSEX { dwLength: std::mem::size_of::<MEMORYSTATUSEX>() as u32, ..Default::default() };
        // SAFETY: `st` is a properly sized MEMORYSTATUSEX with dwLength set.
        match unsafe { GlobalMemoryStatusEx(&mut st) } {
            Ok(()) => json!({ "totalBytes": st.ullTotalPhys, "availableBytes": st.ullAvailPhys }),
            Err(_) => Value::Null,
        }
    };

    let drivers = display_drivers(&hklm);
    let (gpus, gpu_error) = match dxgi_adapters() {
        Ok(list) => (
            list.into_iter()
                .map(|a| {
                    let driver = drivers.iter().find(|d| d.vendor == a.vendor_id && d.device == a.device_id);
                    json!({
                        "name": a.name,
                        "vendorId": format!("0x{:04X}", a.vendor_id),
                        "deviceId": format!("0x{:04X}", a.device_id),
                        "dedicatedVideoMemoryBytes": a.dedicated,
                        "sharedSystemMemoryBytes": a.shared,
                        "isSoftware": a.software,
                        "driverVersion": driver.map(|d| d.version.clone()),
                        "driverDate": driver.map(|d| d.date.clone()),
                        "driverProvider": driver.map(|d| d.provider.clone()),
                    })
                })
                .collect::<Vec<_>>(),
            None,
        ),
        Err(e) => (vec![], Some(e)),
    };

    json!({
        "collectedUtc": crate::paths::now_utc(),
        "cpu": { "name": cpu_name, "logicalProcessors": logical },
        "memory": memory,
        "os": os,
        "gpus": gpus,
        "gpuError": gpu_error,
    })
}

#[cfg(not(windows))]
pub fn collect() -> Value {
    json!({ "collectedUtc": crate::paths::now_utc(), "gpus": [], "gpuError": "hardware queries are implemented for Windows only" })
}

#[cfg(windows)]
struct Adapter {
    name: String,
    vendor_id: u32,
    device_id: u32,
    dedicated: u64,
    shared: u64,
    software: bool,
}

#[cfg(windows)]
fn dxgi_adapters() -> Result<Vec<Adapter>, String> {
    use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIFactory1, DXGI_ADAPTER_FLAG_SOFTWARE};

    // SAFETY: plain COM calls on interfaces owned by this function.
    unsafe {
        let factory: IDXGIFactory1 = CreateDXGIFactory1().map_err(|e| format!("CreateDXGIFactory1 failed: {e}"))?;
        let mut out = Vec::new();
        let mut i = 0;
        while let Ok(adapter) = factory.EnumAdapters1(i) {
            let d = adapter.GetDesc1().map_err(|e| format!("GetDesc1 failed: {e}"))?;
            let len = d.Description.iter().position(|&c| c == 0).unwrap_or(d.Description.len());
            out.push(Adapter {
                name: String::from_utf16_lossy(&d.Description[..len]),
                vendor_id: d.VendorId,
                device_id: d.DeviceId,
                dedicated: d.DedicatedVideoMemory as u64,
                shared: d.SharedSystemMemory as u64,
                software: (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32) != 0,
            });
            i += 1;
        }
        Ok(out)
    }
}

#[cfg(windows)]
struct DisplayDriver {
    vendor: u32,
    device: u32,
    version: String,
    date: String,
    provider: String,
}

/// Display class driver keys: `...\Control\Class\{4d36e968-...}\0000`, `0001`, ...
#[cfg(windows)]
fn display_drivers(hklm: &winreg::RegKey) -> Vec<DisplayDriver> {
    let mut out = Vec::new();
    let Ok(class) = hklm.open_subkey(r"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}")
    else {
        return out;
    };
    for name in class.enum_keys().flatten() {
        if name.len() != 4 || !name.chars().all(|c| c.is_ascii_digit()) {
            continue;
        }
        let Ok(k) = class.open_subkey(&name) else { continue };
        let Ok(matching) = k.get_value::<String, _>("MatchingDeviceId") else { continue };
        let up = matching.to_ascii_uppercase();
        let hex = |tag: &str| {
            up.find(tag).and_then(|p| u32::from_str_radix(up.get(p + 4..p + 8)?, 16).ok())
        };
        let (Some(vendor), Some(device)) = (hex("VEN_"), hex("DEV_")) else { continue };
        out.push(DisplayDriver {
            vendor,
            device,
            version: k.get_value("DriverVersion").unwrap_or_default(),
            date: k.get_value("DriverDate").unwrap_or_default(),
            provider: k.get_value("ProviderName").unwrap_or_default(),
        });
    }
    out
}
