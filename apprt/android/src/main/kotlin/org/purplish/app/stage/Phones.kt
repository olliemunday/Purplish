package org.purplish.app.stage

/** The sizes of a device in mm, and its 3D model: PhoneSpec in ui/Sources/Phone.swift. */
class PhoneSpec(
    val bodyW: Float, val bodyH: Float,
    val screenTop: Float, val screenH: Float, val screenW: Float,
    val homeD: Float, val homeY: Float,   // Home button's width and centre, from the body's top
    val pxW: Int, val pxH: Int,
    val units: Float,                     // the model's height
) {
    val pad: Boolean get() = bodyW > 100
}

/** One look of a device: its model, and what the picker shows of it. */
class Look(val name: String, val model: String, val metal: Long, val front: Long)

class PhoneKind(val boards: List<String>, val spec: PhoneSpec, val looks: List<Look>)

object Phones {
    private val iphone4 = PhoneSpec(58.55f, 115.15f, 20.13f, 74.88f, 49.92f, 11.0f, 104.79f, 640, 960, 4.8566f)
    private val iphone5 = PhoneSpec(58.57f, 123.83f, 17.655f, 88.52f, 49.87f, 10.70f, 114.68f, 640, 1136, 5.2226f)
    private val iphone3gs = PhoneSpec(62.1f, 115.5f, 20.36f, 74.79f, 49.87f, 11.2f, 104.2f, 320, 480, 4.8734f)
    private val iphone2g = PhoneSpec(60.0f, 115.0f, 19.69f, 74.79f, 49.87f, 10.5f, 104.2f, 320, 480, 4.8523f)
    private val ipod1 = PhoneSpec(61.8f, 110.0f, 17.55f, 74.9f, 49.9f, 9.6f, 100.3f, 320, 480, 4.6414f)
    private val ipod2 = PhoneSpec(61.9f, 111.0f, 18.05f, 74.9f, 49.9f, 10.0f, 101.2f, 320, 480, 4.6835f)
    private val ipod4 = PhoneSpec(58.8f, 110.9f, 18.0f, 74.9f, 49.9f, 10.2f, 101.6f, 640, 960, 4.6793f)
    private val ipod5 = PhoneSpec(58.57f, 123.40f, 17.395f, 88.61f, 49.92f, 10.20f, 114.36f, 640, 1136, 5.2068f)
    private val iphone6 = PhoneSpec(66.97f, 138.14f, 17.05f, 104.05f, 58.49f, 10.90f, 129.04f, 750, 1334, 5.8287f)
    private val iphone6s = PhoneSpec(67.12f, 138.29f, 17.12f, 104.05f, 58.49f, 10.90f, 129.11f, 750, 1334, 5.8350f)
    private val ipadMini = PhoneSpec(134.7f, 200.1f, 19.5f, 161.2f, 121.3f, 10.0f, 190.5f, 768, 1024, 8.4395f)
    private val ipad1 = PhoneSpec(189.7f, 242.9f, 22.9f, 197.05f, 147.8f, 11.2f, 231.3f, 768, 1024, 10.2446f)

    private fun one(model: String) = listOf(Look("", model, 0, 0))
    private fun blackWhite(m: String) = listOf(Look("Black", "${m}_black", 0x1a1a1a, 0x0a0a0a),
        Look("White", "${m}_white", 0xe6e6e6, 0xf4f4f4))
    private fun slateSilver(m: String, dark: Long) = listOf(Look("Black & Slate", "${m}_slate", dark, 0x0a0a0a),
        Look("White & Silver", "${m}_white", 0xd6d8d9, 0xf4f4f5))

    /** In the order they came out, as the picker has them. */
    val all = listOf(
        PhoneKind(listOf("m68ap"), iphone2g, one("iphone2g")),
        PhoneKind(listOf("n45ap"), ipod1, one("ipodtouch1g")),
        PhoneKind(listOf("n82ap"), iphone3gs, one("iphone3g")),
        PhoneKind(listOf("n72ap"), ipod2, one("ipodtouch2g")),
        PhoneKind(listOf("n88ap"), iphone3gs, one("iphone3gs")),
        PhoneKind(listOf("k48ap"), ipad1, one("ipad1")),
        PhoneKind(listOf("n90ap", "n92ap"), iphone4, blackWhite("iphone4")),
        PhoneKind(listOf("n81ap"), ipod4, blackWhite("ipodtouch4g")),
        PhoneKind(listOf("n94ap"), iphone4, blackWhite("iphone4s")),
        PhoneKind(listOf("n41ap"), iphone5, slateSilver("iphone5", 0x3a3f45)),
        PhoneKind(listOf("n78ap"), ipod5, listOf(
            Look("Black & Slate", "ipodtouch5g_slate", 0x45474b, 0x0b0b0c),
            Look("White & Silver", "ipodtouch5g_silver", 0xc8c9cb, 0xf3f3f1),
            Look("Pink", "ipodtouch5g_pink", 0xdd7a86, 0xf3f3f1), Look("Yellow", "ipodtouch5g_yellow", 0xe6d94a, 0xf3f3f1),
            Look("Blue", "ipodtouch5g_blue", 0x2b9fd0, 0xf3f3f1), Look("(PRODUCT)RED", "ipodtouch5g_red", 0xd0202a, 0xf3f3f1))),
        PhoneKind(listOf("p105ap"), ipadMini, slateSilver("ipadmini1", 0x3a3f45)),
        PhoneKind(listOf("n51ap"), iphone5, listOf(Look("Space Gray", "iphone5s_spacegray", 0x86878b, 0x0a0a0a),
            Look("Silver", "iphone5s_silver", 0xd8d9d8, 0xf4f4f5), Look("Gold", "iphone5s_gold", 0xdcc6aa, 0xf4f4f5))),
        PhoneKind(listOf("n61ap"), iphone6, listOf(Look("Space Gray", "iphone6_spacegray", 0xa6a7ac, 0x0a0a0a),
            Look("Silver", "iphone6_silver", 0xe2e3e4, 0xf4f4f5), Look("Gold", "iphone6_gold", 0xe3ccb4, 0xf4f4f5))),
        PhoneKind(listOf("n71ap"), iphone6s, listOf(Look("Space Gray", "iphone6s_spacegray", 0xb5b6bb, 0x0a0a0a),
            Look("Silver", "iphone6s_silver", 0xe1e2e3, 0xf4f4f5), Look("Gold", "iphone6s_gold", 0xe2cab2, 0xf4f4f5),
            Look("Rose Gold", "iphone6s_rosegold", 0xebc2bc, 0xf4f4f5))),
    )

    /** null: a board without a model. */
    fun of(board: String): PhoneKind? = all.firstOrNull { board in it.boards }
}
