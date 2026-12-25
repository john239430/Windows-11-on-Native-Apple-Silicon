/* SPDX-License-Identifier: MIT */
using System.Collections.Generic;

namespace AuroraFanControl.Services;

// Best-effort friendly names and grouping for Apple SMC temperature keys.
// The raw 4-character key is always kept; this only adds a human label and a
// category so the UI can group sensors the way Mac Fan Control does.
public static class SensorCatalog
{
    public enum Category { Cpu, Gpu, Storage, Battery, Power, Wireless, System, Other }

    // Exact keys observed on the J414s (M2 Pro), plus common Apple Silicon ones.
    private static readonly Dictionary<string, string> Names = new()
    {
        ["Tp01"] = "CPU P-Cluster 0", ["Tp05"] = "CPU P-Cluster 1",
        ["Tp09"] = "CPU P-Core Group", ["Tp0D"] = "CPU E-Cluster",
        ["Tp0X"] = "CPU Die", ["Tp0b"] = "CPU Package",
        ["Tp0f"] = "CPU Sensor 6", ["Tp0j"] = "CPU Sensor 7",
        ["TB0T"] = "Battery", ["TB1T"] = "Battery Cell 1", ["TB2T"] = "Battery Cell 2",
        ["Tg0T"] = "GPU", ["Tg0D"] = "GPU Die", ["TG0H"] = "GPU Heatsink",
        ["TH0x"] = "SSD (NAND)", ["TH1x"] = "SSD Sensor 1",
        ["Ts0P"] = "Palm Rest", ["Ts0S"] = "Skin / Chassis",
        ["TW0P"] = "Wi-Fi / Airport", ["Ta0P"] = "Ambient",
        ["TaLP"] = "Ambient (Left)", ["TaRP"] = "Ambient (Right)",
        ["TCHP"] = "Charger / PMU", ["TN0D"] = "Northbridge Die",
        ["Tm0P"] = "Mainboard", ["Ts0T"] = "Trackpad",
    };

    public static bool IsTemperature(string key)
        => key.Length == 4 && key[0] == 'T';

    // The human-scale subsystems shown as summary cards.  Each rolls up every
    // raw sensor whose key starts with one of its prefixes (hottest wins), so a
    // machine's 200 per-core CPU readings collapse to a single "CPU" card.
    // Order here is the order of the cards.
    public static readonly (string Name, string[] Prefixes)[] Subsystems =
    {
        ("CPU",     new[] { "Tp", "Te", "Tc", "TV", "Tf" }),
        ("GPU",     new[] { "Tg", "TG" }),
        ("Battery", new[] { "TB" }),
        ("SSD",     new[] { "TH", "Th" }),
        ("Wi-Fi",   new[] { "TW" }),
        ("Ambient", new[] { "Ta", "Ts" }),
        ("Charger", new[] { "TC" }),
    };

    // Index of the subsystem a key belongs to, or -1 if it is not one of the
    // meaningful sensors we surface as a card.
    public static int SubsystemIndex(string key)
    {
        if (key.Length < 2) return -1;
        for (int i = 0; i < Subsystems.Length; i++)
            foreach (var p in Subsystems[i].Prefixes)
                if (key.StartsWith(p)) return i;
        return -1;
    }

    public static string FriendlyName(string key)
        => Names.TryGetValue(key, out var n) ? n : PrefixName(key);

    public static Category Classify(string key)
    {
        if (key.Length < 2) return Category.Other;
        return key[1] switch
        {
            'p' or 'c' or 'C' or 'V' or 'f' => Category.Cpu,
            'g' or 'G' => Category.Gpu,
            'H' or 'h' => Category.Storage,
            'B' => Category.Battery,
            'W' or 'w' => Category.Wireless,
            's' or 'a' or 'm' or 'N' => Category.System,
            _ => Category.Other,
        };
    }

    private static string PrefixName(string key) => key[..2] switch
    {
        "Tp" or "TV" or "Tf" => $"CPU ({key})",
        "Tg" or "TG" => $"GPU ({key})",
        "TH" => $"Storage ({key})",
        "TB" => $"Battery ({key})",
        "TW" => $"Wireless ({key})",
        "Ts" => $"Chassis ({key})",
        "Ta" => $"Ambient ({key})",
        "TC" => $"Power ({key})",
        _ => key,
    };
}
