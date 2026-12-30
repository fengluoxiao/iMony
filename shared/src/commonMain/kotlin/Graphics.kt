package droidmony

enum class GpuSupport { NATIVE, VIRTIO_EXPERIMENTAL, NONE }
enum class GpuStartBlock { NO_GPU, VIRTIO_NODE, NO_VENUS }

/** What Mesa needs in the environment before HarmonyOS starts. */
object Graphics {
    const val VENUS_DRIVER = "vendor/lib64/passthrough/vulkan.venus.so"

    fun support(mali: Boolean, adreno: Boolean, virtio: Boolean): GpuSupport = when {
        mali || adreno -> GpuSupport.NATIVE
        virtio -> GpuSupport.VIRTIO_EXPERIMENTAL
        else -> GpuSupport.NONE
    }

    fun startBlock(support: GpuSupport, virtioNode: Boolean, venusStaged: Boolean): GpuStartBlock? = when (support) {
        GpuSupport.NATIVE -> null
        GpuSupport.NONE -> GpuStartBlock.NO_GPU
        GpuSupport.VIRTIO_EXPERIMENTAL -> when {
            !virtioNode -> GpuStartBlock.VIRTIO_NODE
            !venusStaged -> GpuStartBlock.NO_VENUS
            else -> null
        }
    }

    fun environment(soc: String, mali: Boolean, adrenoHint: () -> Int): Map<String, String> = when {
        // On Tensor G4 (Mali-G715, kbase 1.38) only the first stream in a group runs.
        // Give each subqueue its own group or vkCreateDevice times out on the second one.
        mali && soc == "Tensor G4" -> mapOf("PANVK_KBASE_TILER_IR" to "0")
        adrenoHint() == 1 -> mapOf("FD_DEV_FEATURES" to "enable_tp_ubwc_flag_hint=1")
        else -> emptyMap()
    }
}
