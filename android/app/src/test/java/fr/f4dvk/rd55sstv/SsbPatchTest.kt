package fr.f4dvk.rd55sstv

import fr.f4dvk.rd55sstv.link.SsbPatch
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.io.File
import java.security.MessageDigest

/**
 * Recherche du patch SSB dans un firmware d'origine. Le vrai patch n'est pas
 * dans le dépôt : on en fabrique un faux (même forme), placé dans une image
 * chiffrée comme un .BTF (tools/rt950_btf.py). Le vrai fichier Radtel n'est
 * essayé que si son chemin est donné : RT950_STOCK_BTF=/chemin/du/fichier.BTF.
 */
class SsbPatchTest {
    private val len = 2_000

    private fun sha(b: ByteArray) = MessageDigest.getInstance("SHA-256").digest(b)
        .joinToString("") { "%02x".format(it.toInt() and 0xFF) }

    /** Un faux patch : lignes de 8 octets, 0x15 en tête de la première, puis 0x15 / 0x16. */
    private val patch = ByteArray(len) { i ->
        when {
            i % 8 != 0 -> ((i * 37 + 11) and 0xFF).toByte()
            i == 0 || i % 256 == 0 -> 0x15
            else -> 0x16
        }
    }

    private fun image(): ByteArray {
        val img = ByteArray(40_000) { ((it * 13 + (it shr 9)) and 0xFF).toByte() }
        System.arraycopy(patch, 0, img, 23_456, len)
        return img
    }

    /** Le .BTF de l'image, comme rt950_btf.make (le XOR est sa propre réciproque). */
    private fun btf(img: ByteArray): ByteArray {
        val key = "0123456789ABCDEF".toByteArray()
        val ek = ByteArray(128)
        System.arraycopy(key, 0, ek, 0, 16)
        for (blk in 1 until 8) for (i in 0 until 16) {
            val p = ek[(blk - 1) * 16 + i].toInt() and 0xFF
            ek[blk * 16 + i] = (if (i < 8) (p shl 1) or (p ushr 7) else (p ushr 1) or (p shl 7)).toByte()
        }
        val kb = ByteArray(0x400)
        System.arraycopy(key, 0, kb, 0, 16)
        System.arraycopy(ek, 0, kb, 16, 128)
        val out = img.copyOfRange(0, 0x400) + kb + img.copyOfRange(0x400, img.size)
        for (i in 0x800 until out.size) {
            val b = out[i].toInt() and 0xFF
            if (b == 0 || b == 0xFF) continue
            val x = b xor (ek[i % 128].toInt() and 0xFF)
            if (x == 0 || x == 0xFF) continue
            out[i] = x.toByte()
        }
        return out
    }

    @Test fun fromImage() {
        assertArrayEquals(patch, SsbPatch.extract(image(), len, sha(patch)))
    }

    @Test fun fromBtf() {
        val f = btf(image())
        assertNull(SsbPatch.extract(f.copyOf(0x800), len, sha(patch)))
        assertArrayEquals(image(), SsbPatch.btfImage(f))
        assertArrayEquals(patch, SsbPatch.extract(f, len, sha(patch)))
    }

    @Test fun wrongFingerprint() {
        assertNull(SsbPatch.extract(btf(image()), len, "00".repeat(32)))
    }

    @Test fun stockFirmware() {
        val path = System.getenv("RT950_STOCK_BTF")
        assumeTrue(path != null && File(path).isFile)
        val p = SsbPatch.extract(File(path!!).readBytes())
        assertEquals(SsbPatch.LEN, p?.size)
        assertEquals(SsbPatch.SHA256, sha(p!!))
    }
}
