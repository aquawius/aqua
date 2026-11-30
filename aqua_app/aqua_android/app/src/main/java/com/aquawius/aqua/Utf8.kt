package com.aquawius.aqua

/**
 * 按标准 UTF-8 字节数截断，且不拆开码点：ASCII/NUL 1 字节、补充平面 4 字节。
 * JNI 显式把 UTF-16 转标准 UTF-8，不再使用 GetStringUTFChars 的 Modified UTF-8。
 * 孤立代理项由 JNI 替换为 U+FFFD（3 字节），这里按同样的 3 字节预算。
 */
fun truncateJniUtf8(value: String, maxBytes: Int): String {
    if (maxBytes <= 0) return ""
    if (utf8Bytes(value) <= maxBytes) return value
    val builder = StringBuilder()
    var used = 0
    var index = 0
    while (index < value.length) {
        val codePoint = value.codePointAt(index)
        val bytes = utf8CodePointBytes(codePoint)
        if (used + bytes > maxBytes) break
        builder.appendCodePoint(codePoint)
        used += bytes
        index += Character.charCount(codePoint)
    }
    return builder.toString()
}

private fun utf8Bytes(value: String): Int {
    var bytes = 0
    var index = 0
    while (index < value.length) {
        val codePoint = value.codePointAt(index)
        bytes += utf8CodePointBytes(codePoint)
        index += Character.charCount(codePoint)
    }
    return bytes
}

private fun utf8CodePointBytes(codePoint: Int): Int = when (codePoint) {
    0 -> 1
    in 1..0x7F -> 1
    in 0x80..0x7FF -> 2
    in 0x800..0xFFFF -> 3
    else -> 4
}
