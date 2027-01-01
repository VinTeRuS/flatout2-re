package com.flatout2re.game;

final class HdOptions {
    static String line(String base, int samples, int af, int bias) {
        if (samples == 0 && af == 0 && bias == 0) return "";
        java.util.StringJoiner options = new java.util.StringJoiner(",");
        for (String entry : base.split(",")) {
            String key = entry.split("=", 2)[0].trim();
            if (key.isEmpty() || (samples != 0 && key.equals("d3d9.forceSwapchainMSAA"))
                    || (af != 0 && key.equals("d3d9.samplerAnisotropy"))
                    || (bias != 0 && key.equals("d3d9.samplerLodBias"))) continue;
            options.add(entry.trim());
        }
        if (samples != 0) options.add("d3d9.forceSwapchainMSAA=" + samples);
        if (af != 0) options.add("d3d9.samplerAnisotropy=" + af);
        if (bias != 0) options.add("d3d9.samplerLodBias=" + bias / 100.0);
        return "dxvk_config = " + options + " # FO2-HD\n";
    }
}
