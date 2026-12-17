/* Native linker for GST SROFF objects. See the QLINK manual, chapters 4 and B. */
#include "../includes/filename.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Section Section;
typedef struct Part Part;
typedef struct Module Module;
typedef struct Name Name;
typedef struct Export Export;
typedef struct Reference Reference;

struct Part {
    Part *next;
    Section *section;
    uint32_t address, cursor, length, capacity;
    unsigned char *bytes;
};

struct Section {
    Section *next;
    char *name;
    Part *first, *last;
    int common;
};

struct Name {
    Name *next;
    int id;
    char *text;
    Part *part;
};

struct Export {
    Export *next;
    char *name;
    Part *part;
    uint32_t value;
};

typedef struct Term {
    struct Term *next;
    int sign;
    Name *name;
} Term;

struct Reference {
    Reference *next;
    Part *part;
    Term *terms;
    uint32_t offset, constant;
    unsigned rule;
};

struct Module {
    Name *names;
    Part *part;
};

typedef struct Input {
    struct Input *next;
    char *path, *extract;
    int library;
} Input;

static Section *sections, **section_tail = &sections;
static Part *absolute_parts;
static Export *exports;
static Reference *references;
static Input *inputs, **input_tail = &inputs;
static const char *context;

static void fail(const char *format, ...) {
    va_list args;
    fputs("qlink: ", stderr);
    if (context)
        fprintf(stderr, "%s: ", context);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    exit(EXIT_FAILURE);
}

static void *allocate(size_t size) {
    void *memory = calloc(1, size);
    if (!memory)
        fail("out of memory");
    return memory;
}

static char *copy(const char *text) {
    size_t length = strlen(text) + 1;
    return memcpy(allocate(length), text, length);
}

static int equal(const char *a, const char *b) {
    while (*a && toupper((unsigned char)*a) == toupper((unsigned char)*b)) {
        ++a;
        ++b;
    }
    return toupper((unsigned char)*a) == toupper((unsigned char)*b);
}

static Section *section(const char *name) {
    for (Section *item = sections; item; item = item->next)
        if (equal(item->name, name))
            return item;
    Section *item = allocate(sizeof(*item));
    item->name = copy(name);
    *section_tail = item;
    section_tail = &item->next;
    return item;
}

static Part *subsection(Name *name) {
    if (name->id >= 0)
        fail("invalid section ID %d", name->id);
    if (!name->part) {
        Section *group = section(name->text);
        Part *part = allocate(sizeof(*part));
        part->section = group;
        if (group->last)
            group->last->next = part;
        else
            group->first = part;
        group->last = part;
        name->part = part;
    }
    return name->part;
}

static unsigned byte(FILE *file) {
    int value = fgetc(file);
    if (value == EOF)
        fail("truncated SROFF record");
    return (unsigned)value;
}

static uint32_t integer(FILE *file, unsigned width) {
    uint32_t value = 0;
    while (width--)
        value = (value << 8) | byte(file);
    return value;
}

static int identifier(FILE *file) {
    unsigned value = integer(file, 2);
    return value < 32768 ? (int)value : (int)value - 65536;
}

static char *string(FILE *file) {
    unsigned length = byte(file);
    char *text = allocate(length + 1);
    if (fread(text, 1, length, file) != length)
        fail("truncated SROFF name");
    if (memchr(text, 0, length))
        fail("invalid SROFF name");
    return text;
}

static Name *find_name(Module *module, int id) {
    for (Name *name = module->names; name; name = name->next)
        if (name->id == id)
            return name;
    fail("undefined SROFF ID %d", id);
    return NULL;
}

static Export *find_export(const char *name) {
    for (Export *symbol = exports; symbol; symbol = symbol->next)
        if (equal(symbol->name, name))
            return symbol;
    return NULL;
}

static void add_export(char *name, Part *part, uint32_t value) {
    if (find_export(name))
        fail("multiply defined symbol %s", name);
    Export *symbol = allocate(sizeof(*symbol));
    *symbol = (Export){exports, name, part, value};
    exports = symbol;
}

static uint32_t address_add(uint32_t address, uint32_t length) {
    if (length > UINT32_MAX - address)
        fail("address exceeds 32 bits");
    return address + length;
}

static void reserve(Part *part, uint32_t end) {
    if (!part)
        fail("data outside a section");
    if (end > part->capacity) {
        uint32_t capacity = part->capacity ? part->capacity : 256;
        while (capacity < end && capacity <= UINT32_MAX / 2)
            capacity *= 2;
        if (capacity < end)
            capacity = end;
        unsigned char *bytes = realloc(part->bytes, capacity);
        if (!bytes)
            fail("out of memory");
        memset(bytes + part->capacity, 0, capacity - part->capacity);
        part->bytes = bytes;
        part->capacity = capacity;
    }
    if (end > part->length)
        part->length = end;
}

static void literal(Part *part, unsigned value) {
    if (!part)
        fail("data outside a section");
    reserve(part, address_add(part->cursor, 1));
    part->bytes[part->cursor++] = value;
}

static void read_reference(FILE *file, Module *module) {
    Part *part = module->part;
    if (!part)
        fail("XREF outside a section");
    Reference *reference = allocate(sizeof(*reference));
    reference->part = part;
    reference->offset = part->cursor;
    reference->constant = integer(file, 4);
    reference->rule = byte(file);
    unsigned width = reference->rule & 7;
    if ((width != 1 && width != 2 && width != 4) || (reference->rule & 0x80) || (reference->rule & 0x18) == 0x18)
        fail("invalid XREF rule $%02x", reference->rule);
    Term **tail = &reference->terms;
    unsigned op;
    while ((op = byte(file)) != 0xfb) {
        if (op != '+' && op != '-')
            fail("invalid XREF operator $%02x", op);
        int id = identifier(file);
        Term *term = allocate(sizeof(*term));
        term->sign = op == '+' ? 1 : -1;
        if (id) {
            term->name = find_name(module, id);
            if (id < 0)
                subsection(term->name);
        }
        *tail = term;
        tail = &term->next;
    }
    part->cursor = address_add(part->cursor, width);
    reserve(part, part->cursor);
    reference->next = references;
    references = reference;
}

static void read_module(FILE *file) {
    Module module = {0};
    int value;
    while ((value = fgetc(file)) != EOF) {
        unsigned directive = value == 0xfb ? byte(file) : 0xfb;
        switch (directive) {
        case 0xfb:
            literal(module.part, (unsigned)value);
            break;
        case 1: case 2: {
            char *text = string(file);
            free(text);
            break;
        }
        case 3: {
            Part *part = allocate(sizeof(*part));
            part->address = integer(file, 4);
            part->next = absolute_parts;
            absolute_parts = part;
            module.part = part;
            break;
        }
        case 4: case 0x12: {
            Part *part = subsection(find_name(&module, identifier(file)));
            int common = directive == 0x12 ? 1 : -1;
            if (part->section->common && part->section->common != common)
                fail("conflicting section types for %s", part->section->name);
            part->section->common = common;
            module.part = part;
            break;
        }
        case 5: {
            if (!module.part)
                fail("OFFSET outside a section");
            uint32_t offset = integer(file, 4);
            reserve(module.part, offset);
            module.part->cursor = offset;
            break;
        }
        case 6: {
            char *name = string(file);
            uint32_t offset = integer(file, 4);
            int id = identifier(file);
            add_export(name, id ? subsection(find_name(&module, id)) : NULL, offset);
            break;
        }
        case 7:
            read_reference(file, &module);
            break;
        case 0x10: {
            Name *name = allocate(sizeof(*name));
            name->id = identifier(file);
            if (!name->id)
                fail("cannot define ID zero");
            name->text = string(file);
            name->next = module.names;
            module.names = name;
            break;
        }
        case 0x13:
            return;
        default:
            fail("unsupported SROFF directive FB %02X", directive);
        }
    }
    if (ferror(file))
        fail("cannot read object");
    fail("missing SROFF END record");
}

static int unresolved(const char *name) {
    if (find_export(name))
        return 0;
    for (Reference *ref = references; ref; ref = ref->next)
        for (Term *term = ref->terms; term; term = term->next)
            if (term->name && term->name->id > 0 && equal(term->name->text, name))
                return 1;
    return 0;
}

/* Scan archive members without adding their symbols or sections to the link. */
static int select_module(FILE *file, const Input *input) {
    int selected = 0;
    int value;
    while ((value = fgetc(file)) != EOF) {
        if (value != 0xfb)
            continue;
        unsigned directive = byte(file);
        switch (directive) {
        case 1: case 2: case 6: {
            char *text = string(file);
            if (directive == 1 && input->extract) {
                text[strcspn(text, " \t")] = 0;
                selected = equal(text, input->extract);
            }
            if (directive == 6) {
                integer(file, 4);
                identifier(file);
                if (input->library && unresolved(text))
                    selected = 1;
            }
            free(text);
            break;
        }
        case 3: case 5:
            integer(file, 4);
            break;
        case 4: case 0x12:
            identifier(file);
            break;
        case 7:
            integer(file, 4);
            byte(file);
            while (byte(file) != 0xfb)
                identifier(file);
            break;
        case 0x10:
            identifier(file);
            free(string(file));
            break;
        case 0x13:
            return selected;
        case 0xfb:
            break;
        default:
            fail("unsupported SROFF directive FB %02X", directive);
        }
    }
    fail("missing SROFF END record");
    return 0;
}

static void read_object(const Input *input) {
    context = input->path;
    FILE *file = fopen(input->path, "rb");
    if (!file)
        fail("%s", strerror(errno));
    int found = 0, first;
    while ((first = fgetc(file)) != EOF) {
        ungetc(first, file);
        if (input->library || input->extract) {
            long position = ftell(file);
            if (position < 0)
                fail("cannot locate archive member");
            if (!select_module(file, input))
                continue;
            if (fseek(file, position, SEEK_SET))
                fail("cannot rewind archive member");
        }
        read_module(file);
        found = 1;
        if (input->extract)
            break;
    }
    if (ferror(file))
        fail("cannot read object");
    if (input->extract && !found)
        fail("module %s not found", input->extract);
    fclose(file);
    context = NULL;
}

static uint32_t align_word(uint32_t address) {
    return address_add(address, address & 1);
}

static uint32_t section_length(const Section *group) {
    uint32_t length = 0;
    for (const Part *part = group->first; part; part = part->next) {
        uint32_t end = group->common == 1 ? part->length : address_add(align_word(length), part->length);
        if (end > length)
            length = end;
    }
    return length;
}

static int overlap(uint32_t start, uint32_t end, const Part *part) {
    return start < end && part->length && start < address_add(part->address, part->length)
        && part->address < end;
}

static uint32_t layout(uint32_t start) {
    uint32_t address = start, absolute_end = start;
    for (const Part *part = absolute_parts; part; part = part->next) {
        uint32_t end = address_add(part->address, part->length);
        for (const Part *other = part->next; other; other = other->next)
            if (overlap(part->address, end, other))
                fail("overlapping absolute sections at $%08" PRIx32, part->address);
        if (part->address >= start && end > absolute_end)
            absolute_end = end;
    }

    for (Section *group = sections; group; group = group->next) {
        address = align_word(address);
        uint32_t length = section_length(group);
        const Part *blocker;
        do {
            blocker = absolute_parts;
            while (blocker && !overlap(address, address_add(address, length), blocker))
                blocker = blocker->next;
            if (blocker)
                address = align_word(address_add(blocker->address, blocker->length));
        } while (blocker);
        uint32_t cursor = address;
        for (Part *part = group->first; part; part = part->next) {
            part->address = group->common == 1 ? address : align_word(cursor);
            cursor = address_add(part->address, part->length);
        }
        address = address_add(address, length);
    }
    return align_word(address > absolute_end ? address : absolute_end);
}

static uint32_t term_value(const Term *term, uint32_t position) {
    if (!term->name)
        return position;
    if (term->name->id < 0)
        return term->name->part->address;
    Export *symbol = find_export(term->name->text);
    if (!symbol)
        fail("undefined symbol %s at $%08" PRIx32, term->name->text, position);
    return symbol->value + (symbol->part ? symbol->part->address : 0);
}

static void relocate(void) {
    for (Reference *ref = references; ref; ref = ref->next) {
        unsigned width = ref->rule & 7;
        uint32_t position = address_add(ref->part->address, ref->offset);
        uint32_t value = ref->constant;
        for (Term *term = ref->terms; term; term = term->next) {
            uint32_t term_address = term_value(term, position);
            value += term->sign > 0 ? term_address : 0u - term_address;
        }
        if (ref->rule & 0x20)
            value -= position;
        if (ref->rule & 0x40)
            fail("runtime relocation at $%08" PRIx32 " is unsupported", position);
        if (width != 4) {
            int64_t signed_value = value <= INT32_MAX ? (int64_t)value : (int64_t)value - INT64_C(0x100000000);
            int64_t limit = INT64_C(1) << (width * 8 - 1);
            int64_t minimum = (ref->rule & 0x10) ? 0 : -limit;
            int64_t maximum = (ref->rule & 8) ? limit - 1 : 2 * limit - 1;
            if (signed_value < minimum || signed_value > maximum)
                fail("relocation out of range at $%08" PRIx32 ": %" PRId64, position, signed_value);
        }
        for (unsigned i = 0; i < width; ++i)
            ref->part->bytes[ref->offset + i] = (unsigned char)(value >> ((width - 1 - i) * 8));
    }
}

static void add_input(const char *path, int library, const char *extract) {
    Input *input = allocate(sizeof(*input));
    input->path = copy(path);
    input->library = library;
    input->extract = extract ? copy(extract) : NULL;
    *input_tail = input;
    input_tail = &input->next;
}

static uint32_t parse_number(const char *text) {
    char *end;
    int base = 10;
    if (*text == '$') {
        ++text;
        base = 16;
    } else if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
        base = 16;
    }
    if (!isxdigit((unsigned char)*text))
        fail("expected a number");
    errno = 0;
    uintmax_t value = strtoumax(text, &end, base);
    if (errno || value > UINT32_MAX)
        fail("number is out of range");
    if (equal(end, "k")) {
        if (value > UINT32_MAX / 1024)
            fail("number is out of range");
        value *= 1024;
    } else if (*end) {
        fail("invalid number %s", text);
    }
    return (uint32_t)value;
}

typedef struct {
    const char *output;
    uint32_t origin, dataspace;
    unsigned filetype;
    int no_program, map;
} Options;

static char *relative_path(const char *control, const char *path, const char *suffix) {
    const char *slash = strrchr(control, '/');
    const char *backslash = strrchr(control, '\\');
    if (backslash && (!slash || backslash > slash))
        slash = backslash;
    size_t length = slash && *path != '/' && *path != '\\' &&
        !(path[0] && path[1] == ':') ? (size_t)(slash - control + 1) : 0;
    char *result = allocate(length + strlen(path) + strlen(suffix) + 1);
    memcpy(result, control, length);
    strcpy(result + length, path);
    strcat(result, suffix);
    return result;
}

static char *matching_input(const char *path) {
    char *match;
    enum filename_result status = resolve_filename(path, &match);
    if (status == FILENAME_AMBIGUOUS)
        fail("ambiguous filename %s", path);
    if (status == FILENAME_NOMEM)
        fail("out of memory resolving %s", path);
    return match;
}

static char *find_input(const char *control, const char *name) {
    const char *const suffixes[] = {"", "_rel"};
    for (size_t i = 0; i < sizeof(suffixes) / sizeof(*suffixes); ++i) {
        char *path = relative_path(control, name, suffixes[i]);
        char *match = matching_input(path);
        free(path);
        if (match)
            return match;
    }
    fail("cannot find object %s", name);
    return NULL;
}

/* Control-file words may be quoted so host paths can contain spaces. */
static char *word(char **cursor) {
    char *start = *cursor;
    while (isspace((unsigned char)*start))
        ++start;
    if (!*start || *start == ';')
        return NULL;
    char *end = start;
    if (*start == '"' || *start == '\'') {
        end = strchr(start + 1, *start);
        if (!end)
            fail("unterminated quoted argument");
        ++start;
    } else {
        while (*end && *end != ';' && !isspace((unsigned char)*end))
            ++end;
    }
    int comment = *end == ';';
    *cursor = *end ? end + 1 : end;
    *end = 0;
    if (comment)
        *cursor = end;
    return start;
}

static void read_control(const char *path, Options *options) {
    FILE *file = fopen(path, "r");
    if (!file) {
        context = path;
        fail("%s", strerror(errno));
    }
    char line[4096], location[4096];
    unsigned line_number = 0;
    while (fgets(line, sizeof(line), file)) {
        snprintf(location, sizeof(location), "%s:%u", path, ++line_number);
        context = location;
        if (!strchr(line, '\n') && !feof(file))
            fail("control line is too long");
        char *cursor = line;
        char *command = word(&cursor);
        if (!command || *command == '*')
            continue;
        char *arg = word(&cursor);
        if (!arg)
            fail("missing argument for %s", command);
        char *extract = NULL;
        if (equal(command, "EXTRACT")) {
            char *from = word(&cursor);
            if (!from || !equal(from, "FROM"))
                fail("expected EXTRACT module FROM archive");
            extract = arg;
            arg = word(&cursor);
            if (!arg)
                fail("missing archive for EXTRACT");
        }
        if (word(&cursor))
            fail("unexpected argument for %s", command);
        if (equal(command, "INPUT") || equal(command, "LIBRARY") || extract) {
            char *name = find_input(path, arg);
            add_input(name, equal(command, "LIBRARY"), extract);
            free(name);
        } else if (equal(command, "SECTION")) {
            section(arg);
        } else if (equal(command, "OFFSET")) {
            options->origin = parse_number(arg);
        } else if (equal(command, "DATA")) {
            options->dataspace = parse_number(arg);
        } else if (equal(command, "FILETYPE")) {
            options->filetype = parse_number(arg);
            if (options->filetype > 255)
                fail("FILETYPE exceeds 255");
        } else if (equal(command, "PROGRAM")) {
            options->output = relative_path(path, arg, "");
        } else {
            fail("unsupported control command %s", command);
        }
    }
    context = path;
    if (ferror(file))
        fail("cannot read control file");
    fclose(file);
    context = NULL;
}

static void write_image(const char *path, uint32_t origin, uint32_t end) {
    context = path;
    uint32_t length = end - origin;
    unsigned char *image = allocate(length ? length : 1);
    for (Section *group = sections; group; group = group->next)
        for (Part *part = group->first; part; part = part->next)
            if (part->length)
                memcpy(image + (part->address - origin), part->bytes, part->length);
    for (Part *part = absolute_parts; part; part = part->next) {
        if (!part->length)
            continue;
        if (part->address < origin) {
            fprintf(stderr, "qlink: skipping absolute section below OFFSET at $%08" PRIx32 "\n", part->address);
            continue;
        }
        memcpy(image + (part->address - origin), part->bytes, part->length);
    }
    FILE *file = fopen(path, "wb");
    if (!file)
        fail("%s", strerror(errno));
    if (fwrite(image, 1, length, file) != length || fclose(file))
        fail("cannot write output");
    free(image);
    context = NULL;
}

static const char *option_argument(int argc, char **argv, int *index) {
    if (*index + 1 == argc)
        fail("missing argument for %s", argv[*index]);
    return argv[++*index];
}

int main(int argc, char **argv) {
    Options options = {.filetype = 1};
    const char *output = NULL;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (equal(arg, "-with")) {
            const char *requested = option_argument(argc, argv, &i);
            char *path = matching_input(requested);
            if (!path) {
                char *with_suffix = relative_path("", requested, "_link");
                path = matching_input(with_suffix);
                free(with_suffix);
            }
            read_control(path ? path : requested, &options);
            free(path);
        } else if (equal(arg, "-prog") || equal(arg, "-o")) {
            output = option_argument(argc, argv, &i);
        } else if (equal(arg, "-noprog")) {
            options.no_program = 1;
        } else if (equal(arg, "-map")) {
            options.map = 1;
        } else if (equal(arg, "-nolist")) {
            options.map = 0;
        } else if (equal(arg, "--help") || equal(arg, "-h")) {
            puts("usage: qlink [-with control] [-prog output | -noprog] [-map] [object ...]");
            return EXIT_SUCCESS;
        } else if (*arg == '-') {
            fail("unknown option %s", arg);
        } else {
            char *path = find_input("", arg);
            add_input(path, 0, NULL);
            free(path);
        }
    }
    if (!inputs)
        fail("no input objects");
    if (output)
        options.output = output;
    if (!options.output && !options.no_program)
        fail("specify the output with -prog or -o");
    for (Input *input = inputs; input; input = input->next)
        read_object(input);
    uint32_t end = layout(options.origin);
    relocate();
    if (!options.no_program)
        write_image(options.output, options.origin, end);
    if (options.map) {
        for (Section *group = sections; group; group = group->next)
            for (Part *part = group->first; part; part = part->next)
                printf("%08" PRIx32 " %08" PRIx32 " %s\n", part->address, part->length, group->name);
        printf("Image: %" PRIu32 " bytes, dataspace: %" PRIu32 ", file type: %u\n",
               end - options.origin, options.dataspace, options.filetype);
    }
    return EXIT_SUCCESS;
}
