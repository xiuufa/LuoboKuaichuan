package com.lobo.app.data

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import com.lobo.app.util.MimeTypes
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.util.zip.CRC32
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/** 普通文件上传源。 */
class FileUploadSource(
    private val file: File,
    override val mime: String = MimeTypes.forFileName(file.name)
) : Uploader.Source() {
    override val name: String get() = file.name
    override val size: Long get() = file.length()
    override fun open(): InputStream = FileInputStream(file)
}

/**
 * content:// Uri 上传源（系统分享、文件选择器、其它应用发来的文件）。
 * 名称与大小从 OpenableColumns 查询；大小未知时由调用方先拷贝到缓存目录。
 */
class UriUploadSource(
    private val context: Context,
    private val uri: Uri,
    fallbackName: String = "shared_file"
) : Uploader.Source() {

    private val resolver = context.contentResolver
    private val query: Pair<String, Long> = queryMeta(fallbackName)

    override val name: String get() = query.first
    override val size: Long get() = query.second
    override val mime: String get() = resolver.getType(uri) ?: MimeTypes.forFileName(name)

    override fun open(): InputStream =
        resolver.openInputStream(uri) ?: throw IOException("无法读取文件: $uri")

    private fun queryMeta(fallbackName: String): Pair<String, Long> {
        var name = guessName(fallbackName)
        var size = -1L
        try {
            resolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE), null, null, null)
                ?.use { cursor ->
                    if (cursor.moveToFirst()) {
                        val nameIndex = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME)
                        if (nameIndex >= 0 && !cursor.isNull(nameIndex)) {
                            name = cleanName(cursor.getString(nameIndex)) ?: name
                        }
                        val sizeIndex = cursor.getColumnIndex(OpenableColumns.SIZE)
                        if (sizeIndex >= 0 && !cursor.isNull(sizeIndex)) {
                            size = cursor.getLong(sizeIndex)
                        }
                    }
                }
        } catch (_: Throwable) {
        }
        return name to size
    }

    private fun guessName(fallbackName: String): String {
        val fromUri = when (uri.scheme) {
            "file" -> uri.path?.let { File(it).name }
            else -> uri.lastPathSegment
        }
        return cleanName(fromUri) ?: cleanName(fallbackName) ?: "shared_file"
    }

    private fun cleanName(raw: String?): String? {
        val name = raw?.trim()?.substringAfterLast('/')?.substringAfterLast('\\')
        return if (name.isNullOrEmpty() || name == "." || name == "..") null else name
    }

    companion object {
        /** 把 content:// 拷贝到缓存目录，返回普通文件源（用于大小未知或需要稳定路径的场景）。 */
        fun copyToCache(context: Context, uri: Uri, name: String? = null): FileUploadSource {
            val source = UriUploadSource(context, uri, name ?: "shared_file")
            val dir = File(context.cacheDir, "incoming").apply { mkdirs() }
            // 缓存文件名尽量保留原始文件名，重名时才加时间戳前缀。
            val plainName = source.name
            var target = File(dir, plainName)
            if (target.exists()) target = File(dir, "${System.currentTimeMillis()}_$plainName")
            context.contentResolver.openInputStream(uri)?.use { input ->
                target.outputStream().use { output -> input.copyTo(output, 256 * 1024) }
            } ?: throw IOException("无法读取文件: $uri")
            return FileUploadSource(target)
        }
    }
}

/** 文件夹上传源：指向打包好的临时 zip，上传结束后自动删掉缓存。 */
class FolderUploadSource(
    private val zipFile: File,
    override val folder: String
) : Uploader.Source() {
    override val name: String get() = zipFile.name
    override val size: Long get() = zipFile.length()
    override val mime: String get() = "application/zip"
    override fun open(): InputStream = FileInputStream(zipFile)
    override fun release() {
        runCatching { zipFile.delete() }
    }
}

/**
 * 把系统目录选择器（ACTION_OPEN_DOCUMENT_TREE）选中的文件夹打成 store 模式 zip。
 *
 * - 不压缩：局域网传得快，且三端解包都不需要引入压缩库；
 * - 每个文件读两遍（先算 CRC/大小再写入），内存占用恒定，适合大文件夹。
 */
object FolderPacker {

    private val PROJECTION = arrayOf(
        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
        DocumentsContract.Document.COLUMN_MIME_TYPE
    )

    fun pack(context: Context, treeUri: Uri): FolderUploadSource {
        val folderName = sanitize(queryName(context, treeUri) ?: "文件夹")
        val outDir = File(context.cacheDir, "packs").apply { mkdirs() }
        val zipFile = uniqueFile(outDir, "$folderName.zip")
        val rootId = DocumentsContract.getTreeDocumentId(treeUri)
        val rootUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, rootId)
        val packed = try {
            ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zos ->
                packChildren(context, treeUri, rootId, "", zos)
            }
        } catch (t: Throwable) {
            zipFile.delete()
            throw IOException(t.message ?: "打包文件夹失败", t)
        }
        if (packed == 0) {
            zipFile.delete()
            throw IOException("文件夹是空的")
        }
        return FolderUploadSource(zipFile, folderName)
    }

    private fun packChildren(
        context: Context,
        treeUri: Uri,
        parentId: String,
        prefix: String,
        zos: ZipOutputStream
    ): Int {
        var count = 0
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, parentId)
        context.contentResolver.query(children, PROJECTION, null, null, null)?.use { cursor ->
            while (cursor.moveToNext()) {
                val docId = cursor.getString(0) ?: continue
                val name = cursor.getString(1)?.takeIf { it.isNotBlank() } ?: continue
                val mime = cursor.getString(2).orEmpty()
                val childUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, docId)
                if (mime == DocumentsContract.Document.MIME_TYPE_DIR) {
                    count += packChildren(context, treeUri, docId, "$prefix$name/", zos)
                } else if (writeEntry(context, childUri, prefix + name, zos)) {
                    count++
                }
            }
        }
        return count
    }

    private fun writeEntry(context: Context, uri: Uri, entryName: String, zos: ZipOutputStream): Boolean {
        val crc = CRC32()
        var size = 0L
        try {
            context.contentResolver.openInputStream(uri)?.use { input ->
                val buffer = ByteArray(256 * 1024)
                while (true) {
                    val read = input.read(buffer)
                    if (read < 0) break
                    crc.update(buffer, 0, read)
                    size += read
                }
            } ?: return false
        } catch (_: Throwable) {
            return false
        }
        val entry = ZipEntry(entryName).apply {
            method = ZipEntry.STORED
            this.size = size
            compressedSize = size
            this.crc = crc.value
        }
        zos.putNextEntry(entry)
        context.contentResolver.openInputStream(uri)?.use { input ->
            input.copyTo(zos, 256 * 1024)
        } ?: run {
            zos.closeEntry()
            return false
        }
        zos.closeEntry()
        return true
    }

    private fun queryName(context: Context, treeUri: Uri): String? {
        val rootId = runCatching { DocumentsContract.getTreeDocumentId(treeUri) }.getOrNull() ?: return null
        val uri = DocumentsContract.buildDocumentUriUsingTree(treeUri, rootId)
        return runCatching {
            context.contentResolver.query(
                uri,
                arrayOf(DocumentsContract.Document.COLUMN_DISPLAY_NAME),
                null, null, null
            )?.use { cursor ->
                if (cursor.moveToFirst()) cursor.getString(0)?.takeIf { it.isNotBlank() } else null
            }
        }.getOrNull()
    }

    private fun sanitize(raw: String): String =
        raw.replace(Regex("[\\\\/:*?\"<>|\\r\\n\\t]"), "_").trim().ifBlank { "文件夹" }

    private fun uniqueFile(dir: File, name: String): File {
        var target = File(dir, name)
        if (!target.exists()) return target
        val dot = name.lastIndexOf('.')
        val base = if (dot > 0) name.substring(0, dot) else name
        val ext = if (dot > 0) name.substring(dot) else ""
        var index = 1
        while (true) {
            target = File(dir, "$base($index)$ext")
            if (!target.exists()) return target
            index++
        }
    }
}
