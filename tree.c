// tree.c — Tree object serialization and construction
//
// PROVIDED functions: get_file_mode, tree_parse, tree_serialize
// TODO functions:     tree_from_index
//
// Binary tree format (per entry, concatenated with no separators):
//   "<mode-as-ascii-octal> <name>\0<32-byte-binary-hash>"
//
// Example single entry (conceptual):
//   "100644 hello.txt\0" followed by 32 raw bytes of SHA-256

#include "tree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "index.h"

// ─── Mode Constants ─────────────────────────────────────────────────────────

#define MODE_FILE      0100644
#define MODE_EXEC      0100755
#define MODE_DIR       0040000

// ─── PROVIDED ───────────────────────────────────────────────────────────────

// Determine the object mode for a filesystem path.
uint32_t get_file_mode(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;

    if (S_ISDIR(st.st_mode))  return MODE_DIR;
    if (st.st_mode & S_IXUSR) return MODE_EXEC;
    return MODE_FILE;
}

// Parse binary tree data into a Tree struct safely.
// Returns 0 on success, -1 on parse error.
int tree_parse(const void *data, size_t len, Tree *tree_out) {
    tree_out->count = 0;
    const uint8_t *ptr = (const uint8_t *)data;
    const uint8_t *end = ptr + len;

    while (ptr < end && tree_out->count < MAX_TREE_ENTRIES) {
        TreeEntry *entry = &tree_out->entries[tree_out->count];

        // 1. Safely find the space character for the mode
        const uint8_t *space = memchr(ptr, ' ', end - ptr);
        if (!space) return -1; // Malformed data

        // Parse mode into an isolated buffer
        char mode_str[16] = {0};
        size_t mode_len = space - ptr;
        if (mode_len >= sizeof(mode_str)) return -1;
        memcpy(mode_str, ptr, mode_len);
        entry->mode = strtol(mode_str, NULL, 8);

        ptr = space + 1; // Skip space

        // 2. Safely find the null terminator for the name
        const uint8_t *null_byte = memchr(ptr, '\0', end - ptr);
        if (!null_byte) return -1; // Malformed data

        size_t name_len = null_byte - ptr;
        if (name_len >= sizeof(entry->name)) return -1;
        memcpy(entry->name, ptr, name_len);
        entry->name[name_len] = '\0'; // Ensure null-terminated

        ptr = null_byte + 1; // Skip null byte

        // 3. Read the 32-byte binary hash
        if (ptr + HASH_SIZE > end) return -1; 
        memcpy(entry->hash.hash, ptr, HASH_SIZE);
        ptr += HASH_SIZE;

        tree_out->count++;
    }
    return 0;
}

// Helper for qsort to ensure consistent tree hashing
static int compare_tree_entries(const void *a, const void *b) {
    return strcmp(((const TreeEntry *)a)->name, ((const TreeEntry *)b)->name);
}

// Serialize a Tree struct into binary format for storage.
// Caller must free(*data_out).
// Returns 0 on success, -1 on error.
int tree_serialize(const Tree *tree, void **data_out, size_t *len_out) {
    // Estimate max size: (6 bytes mode + 1 byte space + 256 bytes name + 1 byte null + 32 bytes hash) per entry
    size_t max_size = tree->count * 296; 
    uint8_t *buffer = malloc(max_size);
    if (!buffer) return -1;

    // Create a mutable copy to sort entries (Git requirement)
    Tree sorted_tree = *tree;
    qsort(sorted_tree.entries, sorted_tree.count, sizeof(TreeEntry), compare_tree_entries);

    size_t offset = 0;
    for (int i = 0; i < sorted_tree.count; i++) {
        const TreeEntry *entry = &sorted_tree.entries[i];
        
        // Write mode and name (%o writes octal correctly for Git standards)
        int written = sprintf((char *)buffer + offset, "%o %s", entry->mode, entry->name);
        offset += written + 1; // +1 to step over the null terminator written by sprintf
        
        // Write binary hash
        memcpy(buffer + offset, entry->hash.hash, HASH_SIZE);
        offset += HASH_SIZE;
    }

    *data_out = buffer;
    *len_out = offset;
    return 0;
}

// Forward declaration of object_write if not in an included header
int object_write(ObjectType type, const void *data, size_t len, ObjectID *id_out);

static int write_tree_recursive(const IndexEntry *entries, int count, int depth, ObjectID *id_out) {
    Tree tree = {0};
    int i = 0;

    while (i < count) {
        const char *path = entries[i].path;
        const char *slash = strchr(path + depth, '/');

        if (slash) {
            // 1. Directory Logic
            size_t dir_name_len = slash - (path + depth);
            TreeEntry *te = &tree.entries[tree.count++];
            
            memcpy(te->name, path + depth, dir_name_len);
            te->name[dir_name_len] = '\0';
            te->mode = MODE_DIR;

            int sub_count = 0;
            while (i + sub_count < count && 
                   strncmp(path + depth, entries[i + sub_count].path + depth, dir_name_len) == 0 &&
                   entries[i + sub_count].path[depth + dir_name_len] == '/') {
                sub_count++;
            }

            if (write_tree_recursive(&entries[i], sub_count, depth + dir_name_len + 1, &te->hash) != 0)
                return -1;

            i += sub_count; 
        } else {
            // 2. File Logic
            TreeEntry *te = &tree.entries[tree.count++];
            // Copy filename (portion after the last slash)
            strncpy(te->name, path + depth, sizeof(te->name) - 1);
            te->name[sizeof(te->name) - 1] = '\0';
            
            te->mode = entries[i].mode;
            
            // FIX: Changed .id to .hash to match your IndexEntry definition
            memcpy(te->hash.hash, entries[i].hash.hash, HASH_SIZE);
            i++;
        }
    }

    // 3. Serialize and Write
    void *data = NULL;
    size_t len = 0;
    if (tree_serialize(&tree, &data, &len) != 0) return -1;
    
    // OBJ_TREE is likely defined in pes.h or object.h
    if (object_write(OBJ_TREE, data, len, id_out) != 0) {
        free(data);
        return -1;
    }
    
    free(data);
    return 0;
}

int tree_from_index(ObjectID *id_out) {
    Index idx = {0};
    // Load the index from .pes/index
    if (index_load(&idx) != 0) return -1;

    if (idx.count == 0) {
        // If the index is empty, we can't create a tree
        return -1; 
    }

    // Start the recursive process from the root (depth 0)
    return write_tree_recursive(idx.entries, idx.count, 0, id_out);
}