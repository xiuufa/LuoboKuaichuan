package com.lobo.app.data

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class BoardRepositoryTest {

    private fun newRepo(): Pair<BoardRepository, File> {
        val dir = Files.createTempDirectory("luobo-board").toFile()
        val store = File(dir, "board.json")
        return BoardRepository(dir, store, 100) to dir
    }

    @Test
    fun textSizeIsUtf8ByteCount() {
        val (repo, _) = newRepo()
        val item = repo.addText("修复后测试中文abc", "tester", "t1")
        assertEquals(24L, item.size)
        assertEquals("修复后测试中文abc", item.text)
        assertEquals(BoardItem.KIND_TEXT, item.kind)
        assertEquals(1L, repo.currentVersion())
        assertEquals(1, repo.size())
    }

    @Test
    fun textPersistsAndReloads() {
        val (repo, dir) = newRepo()
        val item = repo.addText("hello 萝卜", "tester", "t1")
        val reloaded = BoardRepository(dir, File(dir, "board.json"), 100)
        val got = reloaded.get(item.id)
        assertNotNull(got)
        assertEquals(item.size, got!!.size)
        assertEquals("hello 萝卜", got.text)
        assertEquals(1L, reloaded.currentVersion())
    }

    @Test
    fun fileLifecycle() {
        val (repo, _) = newRepo()
        val (item, file) = repo.beginFile("a.txt", 5, "text/plain", "s", "s1")
        assertEquals(BoardItem.STATE_RECEIVING, item.state)
        file.writeBytes(byteArrayOf(1, 2, 3, 4, 5))
        repo.appendReceived(item.id, 5)
        assertEquals(5L, repo.get(item.id)!!.received)
        val done = repo.completeFile(item.id)
        assertEquals(BoardItem.STATE_READY, done!!.state)
        assertTrue(repo.fileOf(item.id)!!.isFile)
        // 完成后磁盘名为原始文件名（不带 id 前缀）
        assertEquals("a.txt", repo.fileOf(item.id)!!.name)
        assertEquals(2L, repo.currentVersion())
    }

    @Test
    fun deleteRemovesEntryAndFile() {
        val (repo, _) = newRepo()
        val (item, file) = repo.beginFile("b.bin", 1, "application/octet-stream", "s", "s1")
        file.writeBytes(byteArrayOf(9))
        repo.appendReceived(item.id, 1)
        repo.completeFile(item.id)
        assertTrue(repo.delete(item.id))
        assertNull(repo.get(item.id))
        assertTrue(!file.exists())
    }

    @Test
    fun resendTextCreatesNewEntry() {
        val (repo, _) = newRepo()
        val item = repo.addText("hello", "s", "s1")
        val copy = repo.resend(item.id, "me", "self")!!
        assertNotEquals(item.id, copy.id)
        assertEquals("hello", copy.text)
        assertEquals("me", copy.sender)
        assertEquals(2, repo.size())
    }

    @Test
    fun deleteFileOnlyKeepsRecord() {
        val (repo, _) = newRepo()
        val (item, file) = repo.beginFile("c.txt", 2, "text/plain", "s", "s1")
        file.writeBytes(byteArrayOf(1, 2))
        repo.appendReceived(item.id, 2)
        repo.completeFile(item.id)
        assertTrue(repo.deleteFileOnly(item.id))
        assertTrue(!repo.fileOf(item.id)!!.exists())
        assertEquals(BoardItem.STATE_FAILED, repo.get(item.id)!!.state)
    }

    /** 接收中落盘用 .tmp 后缀，完成后改回原名（传输前后同名）。 */
    @Test
    fun receivingUsesTempSuffixThenRestoresName() {
        val (repo, dir) = newRepo()
        val (item, temp) = repo.beginFile("报告.pdf", 3, "application/pdf", "s", "s1")
        assertEquals("报告.pdf.tmp", temp.name)
        assertEquals("报告.pdf", item.name)
        assertEquals("报告.pdf.tmp", item.fileName)
        temp.writeBytes(byteArrayOf(1, 2, 3))
        repo.appendReceived(item.id, 3)
        val done = repo.completeFile(item.id)!!
        assertEquals("报告.pdf", done.fileName)
        assertEquals(3L, done.received)
        assertEquals("报告.pdf", repo.fileOf(item.id)!!.name)
        assertTrue(!File(dir, "报告.pdf.tmp").exists())
    }

    /** 文件夹包：自动解包成同名目录，zip 保留；删除记录时一起清理。 */
    @Test
    fun folderPackUnzipsAndIsCleanedOnDelete() {
        val sourceDir = Files.createTempDirectory("luobo-pack").toFile()
        val source = File(sourceDir, "packed.zip")
        ZipOutputStream(source.outputStream()).use { zos ->
            zos.putNextEntry(ZipEntry("readme.txt"))
            zos.write("hello".toByteArray())
            zos.closeEntry()
            zos.putNextEntry(ZipEntry("sub/a.txt"))
            zos.write("a".toByteArray())
            zos.closeEntry()
            zos.putNextEntry(ZipEntry("../evil.txt"))
            zos.write("evil".toByteArray())
            zos.closeEntry()
        }
        val (repo, dir) = newRepo()
        val (item, temp) = repo.beginFile(
            "Photos.zip", source.length(), "application/zip", "s", "s1", folder = "Photos"
        )
        assertEquals("Photos.zip.tmp", temp.name)
        assertEquals("Photos", item.folder)
        source.copyTo(temp, overwrite = true)
        repo.appendReceived(item.id, source.length())

        val done = repo.completeFile(item.id)!!
        assertEquals(BoardItem.STATE_READY, done.state)
        assertEquals("Photos", done.folder)
        assertEquals("Photos.zip", done.fileName)
        assertEquals(source.length(), done.received)
        assertEquals("hello", File(dir, "Photos/readme.txt").readText())
        assertEquals("a", File(dir, "Photos/sub/a.txt").readText())
        // zip slip：越界条目不应被写出
        assertTrue(!File(dir, "evil.txt").exists())

        assertTrue(repo.delete(item.id))
        assertTrue(!File(dir, "Photos.zip").exists())
        assertTrue(!File(dir, "Photos").exists())
    }

    /** 启动时把残留的 xxx.zip.tmp 加载进传输板，避免临时大文件悄悄堆积。 */
    @Test
    fun orphanTempZipIsLoadedAndDeletable() {
        val dir = Files.createTempDirectory("luobo-board").toFile()
        val leftover = File(dir, "Leftover.zip.tmp")
        leftover.writeBytes(byteArrayOf(1, 2, 3, 4))
        val repo = BoardRepository(dir, File(dir, "board.json"), 100)
        val item = repo.listNewestFirst().firstOrNull { it.name == "Leftover.zip" }
        assertNotNull(item)
        assertEquals(BoardItem.STATE_FAILED, item!!.state)
        assertEquals("Leftover.zip.tmp", item.fileName)
        assertEquals(4L, item.size)
        assertTrue(repo.delete(item.id))
        assertTrue(!leftover.exists())
    }
}
