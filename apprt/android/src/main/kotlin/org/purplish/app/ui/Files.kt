package org.purplish.app.ui

import android.content.Context
import android.net.Uri
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import android.webkit.MimeTypeMap
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.unit.dp
import java.io.File
import java.io.IOException
import java.text.DateFormat
import java.util.Date
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject

// ui/Sources/Files.swift for Android: the files inside an iOS. The work goes through the guest kernel's own rules
// (native/kern/guestfs.h), so iOS itself is never changed on disk. Paths here are percent-encoded, as
// native/kern/guest_files.h takes and gives them: a name that is no valid text still gets back whole.

/** One item of a folder. */
class GuestFile(val dir: String, val kind: Char, val bytes: Long, val time: Long, val system: Boolean, val name: String,
                val app: String) {
    val path: String get() = join(dir, name)
    val isFolder: Boolean get() = kind == 'd' || kind == 'L'
    val title: String get() = app.ifEmpty { Uri.decode(name) }

    companion object {
        fun join(dir: String, name: String) = (if (dir == "/") "" else dir) + "/" + name
        fun parent(path: String) = path.substringBeforeLast('/').ifEmpty { "/" }
    }
}

/** What Files does, and what its pages share. One operation at a time; it goes on when its page is left. */
class FilesModel(private val context: Context, private val scope: CoroutineScope,
                 private val ask: suspend (id: String, words: List<String>, out: String) -> Unit) {
    var moving by mutableStateOf<Pair<String, String>?>(null)   // the iOS, and the path in it
    var busy by mutableStateOf("")   // what is being done
        private set
    var error by mutableStateOf("")
    var changes by mutableIntStateOf(0)   // the pages read their folder again
        private set
    private val scratch = File(context.cacheDir, "files")
    private var calls = 0

    class Failure(message: String, val passes: Boolean = false) : IOException(message)

    private suspend fun call(id: String, vararg words: String): JSONObject {
        val out = File(context.cacheDir, "files-answer-${calls++}")
        try {
            ask(id, words.toList(), out.path)
            val answer = withContext(Dispatchers.IO) { JSONObject(out.readText()) }
            val code = answer.getString("error")
            if (code.isNotEmpty()) throw Failure(message(code), code == "starting")
            return answer
        } catch (e: org.json.JSONException) {
            throw Failure(message(""))
        } catch (e: java.io.FileNotFoundException) {   // the process was not there, or ended meanwhile
            throw Failure(message("starting"), true)
        } finally {
            out.delete()
        }
    }

    private fun message(code: String) = when (code) {
        "not-started" -> "This iOS has not been started yet. Start it once, then its files can be changed."
        "exists" -> "An item with that name is already there."
        "missing" -> "That item is no longer there."
        "not-folder" -> "That is not a folder."
        "into-itself" -> "A folder cannot be moved into itself."
        "refused" -> "That cannot be changed."
        "no-space" -> "There is not enough space."
        "starting" -> "This iOS is starting or shutting down. Its files are here in a moment."
        else -> "That did not work."
    }

    suspend fun list(id: String, dir: String): List<GuestFile> {
        val all = call(id, "list", dir).getJSONArray("entries")
        return withContext(Dispatchers.Default) {
            val files = List(all.length()) { i ->
                val e = all.getJSONArray(i)
                GuestFile(dir, e.getString(0)[0], e.getLong(1), e.getLong(2), e.getString(3) == "s", e.getString(4),
                    Uri.decode(e.getString(5)))
            }
            if (files.none { it.app.isNotEmpty() }) files else files.sortedWith(compareBy(String.CASE_INSENSITIVE_ORDER) { it.title })
        }
    }

    private fun run(what: String, op: suspend () -> Unit) {
        if (busy.isNotEmpty()) return
        busy = what
        scope.launch {
            try {
                op()
            } catch (e: Failure) {
                error = e.message ?: ""
            } catch (e: IOException) {
                error = if (scratch.usableSpace < 32 shl 20) message("no-space") else "The file could not be copied."
            } catch (e: RuntimeException) {   // a document provider's own trouble
                error = "The file could not be copied."
            } finally {
                withContext(Dispatchers.IO) { scratch.deleteRecursively() }
                busy = ""
                changes++
            }
        }
    }

    fun makeFolder(id: String, dir: String, name: String) =
        run("Creating $name") { call(id, "mkdir", GuestFile.join(dir, encode(name))) }

    fun rename(id: String, file: GuestFile, name: String) =
        run("Renaming ${file.title}") { call(id, "move", file.path, GuestFile.join(file.dir, encode(name))) }

    fun remove(id: String, file: GuestFile) = run("Deleting ${file.title}") { call(id, "remove", file.path) }

    fun moveHere(dir: String) {
        val (id, path) = moving ?: return
        moving = null
        val name = path.substringAfterLast('/')
        run("Moving ${Uri.decode(name)}") { call(id, "move", path, GuestFile.join(dir, name)) }
    }

    /** Documents, or one folder with all in it, into dir. The first failure is told, the others still get in. */
    fun add(id: String, dir: String, picked: List<Uri>, folder: Boolean = false) {
        if (picked.isEmpty()) return
        run(if (picked.size == 1) "Adding" else "Adding ${picked.size} items") {
            var first: IOException? = null
            for (uri in picked) try {
                val copy = withContext(Dispatchers.IO) {
                    scratch.deleteRecursively()
                    scratch.mkdirs()
                    if (folder) copyIn(uri, DocumentsContract.getTreeDocumentId(uri), scratch)
                    else File(scratch, hostName(nameOf(uri))).also { read(uri, it) }
                }
                call(id, "import", encode(copy.path), GuestFile.join(dir, encode(copy.name)))
            } catch (e: IOException) {
                if (first == null) first = e
            }
            first?.let { throw it }
        }
    }

    /** A copy of file to a document, or of a folder into the folder `to`. */
    fun save(id: String, file: String, isFolder: Boolean, to: Uri) = run("Saving ${Uri.decode(file.substringAfterLast('/'))}") {
        val copy = File(scratch, hostName(Uri.decode(file.substringAfterLast('/'))))
        withContext(Dispatchers.IO) { scratch.mkdirs() }
        call(id, "export", file, encode(copy.path))
        withContext(Dispatchers.IO) {
            if (isFolder) copyOut(copy, to, DocumentsContract.buildDocumentUriUsingTree(to, DocumentsContract.getTreeDocumentId(to)))
            else write(copy, to)
        }
    }

    private fun encode(text: String): String = Uri.encode(text, "/")
    private fun hostName(name: String) = name.replace('/', ':').let { if (it.isEmpty() || it == "." || it == "..") "File" else it }

    private fun nameOf(uri: Uri): String = column(uri, android.provider.OpenableColumns.DISPLAY_NAME) ?: "File"

    private fun column(uri: Uri, name: String): String? =
        context.contentResolver.query(uri, arrayOf(name), null, null, null)?.use { if (it.moveToFirst()) it.getString(0) else null }

    private fun read(from: Uri, to: File) {
        val input = context.contentResolver.openInputStream(from) ?: throw IOException("no stream")
        input.use { i -> to.outputStream().use { i.copyTo(it, 1 shl 18) } }
    }

    private fun write(from: File, to: Uri) {
        val output = context.contentResolver.openOutputStream(to, "wt") ?: throw IOException("no stream")
        output.use { o -> from.inputStream().use { it.copyTo(o, 1 shl 18) } }
    }

    private fun copyIn(tree: Uri, document: String, parent: File): File {
        val name = column(DocumentsContract.buildDocumentUriUsingTree(tree, document), Document.COLUMN_DISPLAY_NAME)
        val dir = File(parent, hostName(name ?: "Folder"))
        if (!dir.mkdir()) throw IOException("mkdir")
        val inside = DocumentsContract.buildChildDocumentsUriUsingTree(tree, document)
        val columns = arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_MIME_TYPE, Document.COLUMN_DISPLAY_NAME)
        val children = context.contentResolver.query(inside, columns, null, null, null)?.use { c ->
            buildList<Triple<String, String, String?>> { while (c.moveToNext()) add(Triple(c.getString(0), c.getString(1), c.getString(2))) }
        } ?: throw IOException("no list")
        for ((child, type, childName) in children)
            if (type == Document.MIME_TYPE_DIR) copyIn(tree, child, dir)
            else read(DocumentsContract.buildDocumentUriUsingTree(tree, child), File(dir, hostName(childName ?: "File")))
        return dir
    }

    private fun copyOut(from: File, tree: Uri, parent: Uri) {
        if (java.nio.file.Files.isSymbolicLink(from.toPath())) return   // Android's documents have none
        val type = if (from.isDirectory) Document.MIME_TYPE_DIR else mimeType(from.name)
        val made = DocumentsContract.createDocument(context.contentResolver, parent, type, from.name) ?: throw IOException("not made")
        if (from.isDirectory) from.listFiles().orEmpty().forEach { copyOut(it, tree, made) } else write(from, made)
    }

    companion object {
        fun mimeType(name: String): String =
            MimeTypeMap.getSingleton().getMimeTypeFromExtension(name.substringAfterLast('.', "").lowercase()) ?: "application/octet-stream"
    }
}

/** Places that people look for first: title to path. Only those that this iOS has are shown. */
private val places = listOf(
    "Home" to "/private/var/mobile",
    "Media" to "/private/var/mobile/Media",
    "Documents" to "/private/var/mobile/Documents",
    "Apps" to "/private/var/mobile/Applications",                    // iOS 2-7
    "Apps" to "/private/var/mobile/Containers/Bundle/Application",   // iOS 8 and later
    "App Data" to "/private/var/mobile/Containers/Data/Application",
)

/** page: "<id of the iOS> <folder>" */
@Composable
fun FilesScreen(model: AppModel, page: String) {
    val id = page.substringBefore(' ')
    val dir = page.substringAfter(' ', "/")
    val files = model.files
    val ios = model.catalog?.find(id)
    var entries by remember(page) { mutableStateOf<List<GuestFile>?>(null) }
    var failed by remember(page) { mutableStateOf("") }
    var found by remember(page) { mutableStateOf(emptyList<Pair<String, String>>()) }
    var adding by remember { mutableStateOf(false) }
    var naming by remember { mutableStateOf<Naming?>(null) }
    var deleting by remember { mutableStateOf<GuestFile?>(null) }
    var saving by rememberSaveable { mutableStateOf("") }   // a path: the picker may outlive this screen

    LaunchedEffect(page, files.changes, model.runningId) {
        while (true) try {
            val list = files.list(id, dir)
            // Before the list shows: what comes in above it later is out of sight.
            if (dir == "/") found = places.filter { (_, path) ->
                try {
                    files.list(id, GuestFile.parent(path)).any { it.name == path.substringAfterLast('/') }
                } catch (e: FilesModel.Failure) {
                    false
                }
            }
            entries = list
            failed = ""
            break
        } catch (e: FilesModel.Failure) {
            entries = null
            failed = e.message ?: ""
            if (!e.passes) break
            delay(1000)
        }
    }

    val pickFiles = rememberLauncherForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { files.add(id, dir, it) }
    val pickFolder = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) {
        if (it != null) files.add(id, dir, listOf(it), folder = true)
    }
    val saveFile = rememberLauncherForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) {
        if (it != null) files.save(id, saving, false, it)
    }
    val saveFolder = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) {
        if (it != null) files.save(id, saving, true, it)
    }

    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Column(Modifier.windowInsetsPadding(WindowInsets.safeDrawing), horizontalAlignment = Alignment.CenterHorizontally) {
            Row(Modifier.widthIn(max = 600.dp).fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
                verticalAlignment = Alignment.CenterVertically) {
                IconButton(model::pop) { Icon(Icons.AutoMirrored.Filled.ArrowBack, "Back") }
                Text(if (dir == "/") ios?.title ?: "Files" else Uri.decode(dir.substringAfterLast('/')),
                    Modifier.weight(1f).padding(horizontal = 8.dp).semantics { heading() },
                    style = MaterialTheme.typography.titleLarge, maxLines = 1,
                    overflow = androidx.compose.ui.text.style.TextOverflow.MiddleEllipsis)
                if (files.busy.isNotEmpty()) CircularProgressIndicator(Modifier.padding(12.dp).size(24.dp))
                else if (entries != null) Box {
                    IconButton({ adding = true }) { Icon(Icons.Filled.Add, "Add") }
                    DropdownMenu(adding, { adding = false }) {
                        fun item(what: () -> Unit) = { adding = false; what() }
                        DropdownMenuItem({ Text("Add Files") }, item { pickFiles.launch(arrayOf("*/*")) })
                        DropdownMenuItem({ Text("Add Folder") }, item { pickFolder.launch(null) })
                        DropdownMenuItem({ Text("New Folder") }, item { naming = Naming(null) })
                    }
                }
            }
            if (files.busy.isNotEmpty()) Note(files.busy, Modifier.padding(bottom = 8.dp))
            LazyColumn(Modifier.weight(1f).widthIn(max = 600.dp).fillMaxWidth().padding(horizontal = 16.dp)) {
                if (failed.isNotEmpty()) item { Note(failed, Modifier.padding(8.dp)) }
                if (found.isNotEmpty()) item {
                    Section("Places") {
                        found.forEachIndexed { i, (title, path) ->
                            if (i > 0) Divide()
                            Line(title, onClick = { model.push("files:$id $path") }, opens = true)
                        }
                    }
                }
                val shown = entries
                if (shown != null && shown.isEmpty()) item { Note("This folder is empty.", Modifier.padding(8.dp)) }
                if (shown != null) items(shown, { it.name }) { file ->
                    FileRow(file, files.busy.isEmpty(), { if (file.isFolder) model.push("files:$id ${file.path}") },
                        onRename = { naming = Naming(file) }, onMove = { files.moving = id to file.path }, onDelete = { deleting = file },
                        onSave = {
                            saving = file.path
                            if (file.isFolder) saveFolder.launch(null) else saveFile.launch(Uri.decode(file.name))
                        })
                }
                if (dir == "/" && shown != null) item {
                    Note("Changes reach iOS at once. Apps that are open may only see them after they, or iOS, restart. " +
                        "Grey items are part of iOS itself.", Modifier.padding(8.dp, 16.dp))
                }
            }
            val moving = files.moving?.takeIf { it.first == id }?.second
            if (moving != null) Row(Modifier.widthIn(max = 600.dp).fillMaxWidth().padding(16.dp, 8.dp),
                Arrangement.SpaceBetween, Alignment.CenterVertically) {
                TextButton({ files.moving = null }) { Text("Cancel") }
                TextButton({ files.moveHere(dir) }, enabled = files.busy.isEmpty() && entries != null &&
                    GuestFile.parent(moving) != dir && dir != moving && !dir.startsWith("$moving/")) {
                    Text("Move “${Uri.decode(moving.substringAfterLast('/'))}” Here", maxLines = 1,
                        overflow = androidx.compose.ui.text.style.TextOverflow.MiddleEllipsis)
                }
            }
        }
    }

    naming?.let { n ->
        NameDialog(n, { naming = null }) { name ->
            naming = null
            if (n.file == null) files.makeFolder(id, dir, name)
            else if (name != Uri.decode(n.file.name)) files.rename(id, n.file, name)
        }
    }
    deleting?.let { f ->
        Confirm("Delete ${f.title}?", when {
            f.system -> "${f.title} is part of iOS itself. Deleting it can stop apps or iOS from working. Erase User Data brings it back."
            f.app.isNotEmpty() -> "The app and its data in this folder are deleted. This cannot be undone."
            f.isFolder -> "The folder and everything in it are deleted. This cannot be undone."
            else -> "This cannot be undone."
        }, "Delete", { files.remove(id, f) }, { deleting = null })
    }
    if (files.error.isNotEmpty()) AlertDialog({ files.error = "" }, { TextButton({ files.error = "" }) { Text("OK") } },
        title = { Text("Could not finish") }, text = { Text(files.error) })
}

private class Naming(val file: GuestFile?)   // null: a new folder

@Composable
private fun NameDialog(what: Naming, onNo: () -> Unit, onYes: (String) -> Unit) {
    val old = what.file?.let { Uri.decode(it.name) } ?: ""
    var text by remember { mutableStateOf(TextFieldValue(old, TextRange(old.length))) }
    val name = text.text.trim()
    val focus = remember { FocusRequester() }
    LaunchedEffect(Unit) { focus.requestFocus() }
    AlertDialog(onNo, title = { Text(if (what.file == null) "New Folder" else "Rename") },
        text = { OutlinedTextField(text, { text = it }, Modifier.focusRequester(focus), label = { Text("Name") }, singleLine = true) },
        confirmButton = {
            TextButton({ onYes(name) }, enabled = name.isNotEmpty() && '/' !in name && name != "." && name != "..") {
                Text(if (what.file == null) "Create" else "Rename")
            }
        },
        dismissButton = { TextButton(onNo) { Text("Cancel") } })
}

@Composable
private fun FileRow(file: GuestFile, enabled: Boolean, onOpen: () -> Unit, onRename: () -> Unit, onMove: () -> Unit,
                    onDelete: () -> Unit, onSave: () -> Unit) {
    var menu by remember { mutableStateOf(false) }
    val date = DateFormat.getDateInstance(DateFormat.MEDIUM).format(Date(file.time * 1000))
    val detail = when {
        file.app.isNotEmpty() -> Uri.decode(file.name)
        file.isFolder -> date
        else -> "${size(file.bytes)}, $date"
    }
    Line(file.title + if (file.isFolder) "/" else "", detail, onClick = if (file.isFolder) onOpen else ({ menu = true }),
        titleColor = if (file.system) MaterialTheme.colorScheme.onSurfaceVariant else MaterialTheme.colorScheme.onSurface,
        endStays = true, end = {
            Box {
                IconButton({ menu = true }, enabled = enabled) { Icon(Icons.Filled.MoreVert, "Actions for ${file.title}") }
                DropdownMenu(menu && enabled, { menu = false }) {
                    fun item(what: () -> Unit) = { menu = false; what() }
                    DropdownMenuItem({ Text("Rename") }, item(onRename))
                    DropdownMenuItem({ Text("Move") }, item(onMove))
                    if (file.kind != 'o') DropdownMenuItem({ Text("Save a Copy") }, item(onSave))
                    DropdownMenuItem({ Text("Delete", color = MaterialTheme.colorScheme.error) }, item(onDelete))
                }
            }
        })
}
