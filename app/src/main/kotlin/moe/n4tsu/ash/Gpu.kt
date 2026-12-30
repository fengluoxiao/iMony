package moe.n4tsu.ash

/** Settings for the driver HarmonyOS draws with, determined on Android's side. */
object Gpu {
    @JvmStatic private external fun hint(): Int
    @JvmStatic private external fun probe(): String
    @JvmStatic private external fun vulkanHardware(): String
    @JvmStatic private external fun virtioRenderNode(): String

    internal data class Virtio(val detected: Boolean, val problem: String?)
    internal val virtio by lazy {
        try {
            System.loadLibrary("gpu")
            val hardware = vulkanHardware()
            val problem = virtioRenderNode().ifEmpty { null }
            android.util.Log.i("msh", "Android Vulkan HAL: ${hardware.ifEmpty { "unknown" }}; ${problem ?: "/dev/dri/renderD128 opened as virtio_gpu"}")
            Virtio(hardware.equals("virtio", true) || problem == null, problem)
        } catch (e: LinkageError) {
            android.util.Log.w("msh", "Virtio render node probe", e)
            Virtio(false, "Virtio render node probe failed: ${e.message}")
        }
    }

    @JvmStatic fun environment(): Map<String, String> = try {
        System.loadLibrary("gpu")
        android.util.Log.i("msh", "Android Vulkan probe: ${probe()}")
        droidmony.Graphics.environment(android.os.Build.SOC_MODEL, java.io.File("/dev/mali0").exists()) {
            val h = hint()
            if (h >= 0) android.util.Log.i("msh", "Adreno 740: Android's driver ${if (h == 1) "sets" else "does not set"} the hint for compressed pictures")
            h
        }
    } catch (e: Throwable) { android.util.Log.w("msh", "gpu", e); emptyMap() }
}
