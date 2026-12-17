/* QMAC source expansion and binary layout. See manual sections B.2–B.7. */
#include "jas.h"
#include "proto.h"

#include "../includes/filename.h"
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <sys/stat.h>

#define MAP_BUCKETS 127
#define MAX_DEPTH 100
#define MAX_PASSES 20

typedef struct ArenaBlock {
  struct ArenaBlock *next;
  size_t used, capacity;
  max_align_t data[];
} ArenaBlock;

typedef struct {
  const char *path;
  unsigned line;
} Site;

typedef struct Entry {
  struct Entry *next;
  const char *key;
  const void *value;
} Entry;

typedef struct {
  Entry *buckets[MAP_BUCKETS];
} Map;

typedef struct {
  const char **items;
  size_t count;
} Words;

typedef struct {
  const char *label, *op, *args;
} Fields;

typedef struct RelocTerm {
  const struct RelocTerm *next;
  int id, coefficient;
} RelocTerm;

typedef struct {
  uint32_t number;
  int reloc;
  int missing;
  const RelocTerm *terms;
} Value;

typedef struct Statement Statement;
typedef struct Module Module;
typedef struct Section Section;
typedef struct Group Group;

typedef struct Fixup {
  struct Fixup *next;
  const RelocTerm *terms;
  uint32_t number;
  long offset, pc_base;
  unsigned width;
  int pc_relative;
} Fixup;

typedef struct {
  Value value;
  int pc_relative, emitted;
} OperandReloc;

struct Statement {
  Module *module;
  Site site;
  Fields fields;
  size_t index;
  long address;
  Statement *next;
  Group *group;
  long end;
  OperandReloc operands[2];
  Fixup *fixups, *last_fixup;
};

struct Section {
  Group *group;
  Module *module;
  Statement *first, *last;
  Section *next;
};

struct Group {
  const char *name;
  Section *first, *last;
  Group *next;
  int id, common;
  long start, end;
};

typedef struct {
  Value value;
  Statement *statement;
} Symbol;

typedef struct {
  Site site;
  const char *text;
} SourceLine;

typedef struct {
  Words parameters;
  SourceLine *body;
  size_t count;
  Map labels;
} Macro;

typedef struct {
  const Macro *macro;
  Words args;
  Map variables;
  const char *label, *extent;
  unsigned serial;
} Frame;

typedef struct SroffName {
  struct SroffName *next;
  const char *name;
  unsigned id;
} SroffName;

struct Module {
  Map variables, macros, symbols, imports, registers;
  Map exports;
  const char *path;
  size_t index, count;
  unsigned serial;
  int in_offset;
  uint32_t offset;
  Section *section;
  long *addresses;
  Map sroff_imports;
  SroffName *sroff_names, *last_sroff_name;
  unsigned sroff_import_count;
};

typedef struct {
  Statement *statement;
  int marker;
  Group *group;
} Origin;

static struct {
  ArenaBlock *arena;
  Module *modules, *previous_modules;
  Map exports, previous_exports;
  Group *first_group, *last_group;
  Words sources, includes, section_order;
  const char *output, *listing;
  FILE *listing_stream;
  const char *source_text;
  int group_count;
  size_t size;
  int pad, strict, sroff, no_symbols, errors_only, gst_nolink;
  Site site;
  FILE *lowered;
  Origin *origins;
  size_t origin_count, origin_capacity;
} project;

static void fail(const char *format, ...) {
  extern jmp_buf err_buf;
  va_list args;

  if (project.site.path)
    fprintf(stderr, "%s:%u: ", project.site.path, project.site.line);
  else
    fputs("qmac: ", stderr);
  va_start(args, format);
  if (project.listing_stream) {
    va_list listing_args;
    va_copy(listing_args, args);
    if (project.site.path)
      fprintf(project.listing_stream, "%s:%u: ", project.site.path, project.site.line);
    fputs("error: ", project.listing_stream);
    vfprintf(project.listing_stream, format, listing_args);
    fputc('\n', project.listing_stream);
    if (project.site.path && project.source_text)
      fprintf(project.listing_stream, "  %s\n", project.source_text);
    va_end(listing_args);
  }
  vfprintf(stderr, format, args);
  va_end(args);
  fputc('\n', stderr);
  longjmp(err_buf, 1);
}

static void *arena_alloc(size_t count, size_t size) {
  const size_t alignment = sizeof(max_align_t);
  if (count > (SIZE_MAX - alignment) / size)
    fail("allocation is too large");
  size_t bytes = count * size;
  size_t needed = (bytes + alignment - 1) / alignment * alignment;
  ArenaBlock *block = project.arena;
  if (!block || needed > block->capacity - block->used) {
    size_t capacity = needed > 65536 ? needed : 65536;
    if (capacity > SIZE_MAX - sizeof(*block))
      fail("allocation is too large");
    block = calloc(1, sizeof(*block) + capacity);
    if (!block)
      fail("out of memory");
    block->next = project.arena;
    block->capacity = capacity;
    project.arena = block;
  }
  void *result = (unsigned char *)block->data + block->used;
  block->used += needed;
  return result;
}

static void free_arena(ArenaBlock *block) {
  while (block) {
    ArenaBlock *next = block->next;
    free(block);
    block = next;
  }
}

static const char *slice(const char *start, size_t length) {
  char *result = arena_alloc(length + 1, 1);
  memcpy(result, start, length);
  return result;
}

static const char *format(const char *pattern, ...) {
  va_list args, measure;
  va_start(args, pattern);
  va_copy(measure, args);
  int length = vsnprintf(NULL, 0, pattern, measure);
  va_end(measure);
  if (length < 0)
    fail("cannot format assembler input");
  char *result = arena_alloc((size_t)length + 1, 1);
  vsnprintf(result, (size_t)length + 1, pattern, args);
  va_end(args);
  return result;
}

static const char *change_case(const char *text, int upper) {
  char *result = arena_alloc(strlen(text) + 1, 1);
  for (size_t i = 0; text[i]; ++i)
    result[i] = upper ? toupper((unsigned char)text[i]) : tolower((unsigned char)text[i]);
  return result;
}

static int same(const char *a, const char *b) {
  return strcmp(a, b) == 0;
}

static int starts(const char *text, const char *prefix) {
  return strncmp(text, prefix, strlen(prefix)) == 0;
}

static const char *skip_space(const char *text) {
  while (isspace((unsigned char)*text))
    ++text;
  return text;
}

static const char *trim(const char *start, const char *end) {
  if (start >= end)
    return "";
  while (end > start && isspace((unsigned char)end[-1]))
    --end;
  return slice(start, end - start);
}

static unsigned bucket(const char *key) {
  unsigned hash = 0;
  while (*key)
    hash = hash * 31 + (unsigned char)*key++;
  return hash % MAP_BUCKETS;
}

static const void *get(const Map *map, const char *key) {
  for (Entry *entry = map->buckets[bucket(key)]; entry; entry = entry->next)
    if (same(entry->key, key))
      return entry->value;
  return NULL;
}

static void put(Map *map, const char *key, const void *value) {
  unsigned index = bucket(key);
  for (Entry *entry = map->buckets[index]; entry; entry = entry->next) {
    if (same(entry->key, key)) {
      entry->value = value;
      return;
    }
  }
  Entry *entry = arena_alloc(1, sizeof(*entry));
  *entry = (Entry){map->buckets[index], key, value};
  map->buckets[index] = entry;
}

/* Quoted strings escape their delimiter by doubling it. */
static const char *quote_end(const char *text) {
  char quote = *text++;
  while (*text) {
    if (*text++ == quote) {
      if (*text != quote)
        return text;
      ++text;
    }
  }
  return NULL;
}

static int quoted(const char *text) {
  if (*text != '\'' && *text != '"')
    return 0;
  const char *end = quote_end(text);
  return end && !*end;
}

static const char *unquote(const char *text) {
  size_t length = strlen(text);
  char *result = arena_alloc(length, 1);
  char *write = result;
  for (size_t i = 1; i + 1 < length; ++i) {
    *write++ = text[i];
    if (text[i] == text[0] && text[i + 1] == text[0])
      ++i;
  }
  return result;
}

static const char *macro_string(const char *text) {
  size_t length = strlen(text);
  return length >= 2 && text[0] == '{' && text[length - 1] == '}'
    ? slice(text + 1, length - 2) : text;
}

/* Return the next position outside a quoted or braced string. */
static const char *skip_string(const char *text, int braces) {
  if (*text == '{' && braces) {
    const char *end = strchr(text + 1, '}');
    if (end)
      return end + 1;
  }
  if (*text == '\'' || *text == '"') {
    const char *end = quote_end(text);
    if (end)
      return end;
  }
  return text + 1;
}

typedef enum { SPLIT_COMMAS, SPLIT_SPACES, SPLIT_MACRO } SplitMode;

static Words split(const char *text, SplitMode mode, int comments) {
  size_t length = strlen(text);
  Words words = {arena_alloc(mode == SPLIT_MACRO ? length + 1 : length / 2 + 1, sizeof(char *)), 0};
  const char *start = text;
  int depth = 0, have_word = 0, after_comma = 0;
  while (*text) {
    if (!depth && comments && *text == ';')
      break;
    if (!depth && (*text == ',' || (mode != SPLIT_COMMAS && isspace((unsigned char)*text)))) {
      const char *word = trim(skip_space(start), text);
      if (*word) {
        words.items[words.count++] = word;
        have_word = 1;
        after_comma = 0;
      }
      if (*text == ',') {
        if (mode == SPLIT_MACRO && !have_word)
          words.items[words.count++] = "";
        have_word = 0;
        after_comma = 1;
      }
      start = ++text;
      continue;
    }
    if (*text == '(')
      ++depth;
    else if (*text == ')')
      --depth;
    text = skip_string(text, 1);
  }
  const char *word = trim(skip_space(start), text);
  if (*word || (mode == SPLIT_MACRO && after_comma))
    words.items[words.count++] = word;
  return words;
}

static const char *argument(Words words, size_t index) {
  if (index >= words.count)
    fail("missing operand or macro argument");
  return words.items[index];
}

static Fields fields(const char *line) {
  Fields result = {"", "", ""};
  const char *start = skip_space(line);
  if (!*start || *start == '*' || *start == ';')
    return result;
  const char *end = start + strcspn(start, ":; \t\r\n");
  if (*end == ':' || start == line) {
    result.label = change_case(slice(start, end - start), 0);
    start = skip_space(end + (*end == ':'));
  }
  end = start + strcspn(start, "; \t\r\n");
  result.args = skip_space(end);
  while (end > start && end[-1] == '.')
    --end;
  result.op = change_case(slice(start, end - start), 0);
  return result;
}

static const char *operand_field(const char *text) {
  const char *end = text;
  while (*end && *end != ';' && !isspace((unsigned char)*end))
    end = skip_string(end, 0);
  return slice(text, end - text);
}

static int symbol_start(char c) {
  return isalpha((unsigned char)c) || c == '_' || c == '.';
}

static int symbol_end(char c) {
  return symbol_start(c) || isdigit((unsigned char)c) || c == '$';
}

static Value absolute(uint32_t number) {
  return (Value){.number = number};
}

static int64_t number(Value value) {
  return value.number <= INT32_MAX ? (int64_t)value.number : (int64_t)value.number - 0x100000000LL;
}

static long previous_address(const Statement *stmt) {
  if (project.previous_modules) {
    const Module *previous = &project.previous_modules[stmt->module->index];
    if (stmt->index <= previous->count)
      return previous->addresses[stmt->index];
  }
  return -1;
}

static const RelocTerm *add_term(const RelocTerm *terms, int id, int coefficient) {
  if (terms && terms->id < id) {
    RelocTerm *copy = arena_alloc(1, sizeof(*copy));
    *copy = *terms;
    copy->next = add_term(terms->next, id, coefficient);
    return copy;
  }
  if (terms && terms->id == id) {
    coefficient += terms->coefficient;
    terms = terms->next;
  }
  if (!coefficient)
    return terms;
  RelocTerm *term = arena_alloc(1, sizeof(*term));
  *term = (RelocTerm){terms, id, coefficient};
  return term;
}

static Value location(const Module *module, const Statement *stmt) {
  if (stmt) {
    long address = previous_address(stmt);
    Value value = {.number = address < 0 ? 0 : (uint32_t)address, .reloc = 1, .missing = address < 0};
    if (project.sroff && stmt->group)
      value.terms = add_term(NULL, stmt->group->id, 1);
    return value;
  }
  return (Value){.number = module->offset, .missing = !module->in_offset};
}

static Value lookup_qmac(const Module *module, const char *name) {
  const Symbol *symbol = get(&module->symbols, name);
  if (symbol)
    return symbol->statement ? location(module, symbol->statement) : symbol->value;
  if (project.sroff) {
    const unsigned *id = get(&module->sroff_imports, name);
    if (id)
      return (Value){.reloc = 1, .terms = add_term(NULL, (int)*id, 1)};
  }
  const Value *external = get(&project.previous_exports, name);
  if (external && get(&module->imports, name))
    return *external;
  return (Value){.reloc = 1, .missing = 1};
}

typedef struct {
  const Module *module;
  const Statement *stmt;
  const char *start, *cursor;
  const char *undefined;
} Expression;

static int priority(const char *text) {
  if (starts(text, "<<") || starts(text, ">>"))
    return 4;
  switch (*text) {
  case '&': case '!': return 3;
  case '*': case '/': return 2;
  case '+': case '-': return 1;
  default: return 0;
  }
}

static Value binary_op(char op, Value left, Value right, const char *source) {
  if (left.missing || right.missing)
    return (Value){.reloc = 1, .missing = 1};
  if (op == '+' || op == '-') {
    int sign = op == '+' ? 1 : -1;
    Value result = {.number = left.number + (sign > 0 ? right.number : 0u - right.number),
                    .reloc = left.reloc + sign * right.reloc, .terms = left.terms};
    for (const RelocTerm *term = right.terms; term; term = term->next)
      result.terms = add_term(result.terms, term->id, sign * term->coefficient);
    return result;
  }
  if (left.reloc || right.reloc || left.terms || right.terms)
    fail("nonlinear relocation in %s", source);
  switch (op) {
  case '&': return absolute(left.number & right.number);
  case '!': return absolute(left.number | right.number);
  case '*': return absolute(left.number * right.number);
  case '/':
    if (!right.number)
      fail("division by zero in %s", source);
    return absolute((uint32_t)(number(left) / number(right)));
  case '<': case '>':
    if (right.number > 32)
      fail("invalid shift count in %s", source);
    if (right.number == 32)
      return absolute(0);
    return absolute(op == '<' ? left.number << right.number : left.number >> right.number);
  }
  fail("invalid operator in %s", source);
  return absolute(0);
}

static Value parse_expression(Expression *expr, int minimum);

static Value expression_term(Expression *expr) {
  const char *term = skip_space(expr->cursor);
  char first = *term;
  if (first == '+' || first == '-') {
    expr->cursor = term + 1;
    Value value = parse_expression(expr, 5);
    if (first == '-') {
      value.number = 0u - value.number;
      value.reloc = -value.reloc;
      const RelocTerm *terms = value.terms;
      value.terms = NULL;
      for (; terms; terms = terms->next)
        value.terms = add_term(value.terms, terms->id, -terms->coefficient);
    }
    return value;
  }
  if (first == '(') {
    expr->cursor = term + 1;
    Value value = parse_expression(expr, 1);
    if (*expr->cursor != ')')
      fail("unclosed expression %s", expr->start);
    ++expr->cursor;
    return value;
  }
  if (first == '*') {
    expr->cursor = term + 1;
    Value value = location(expr->module, expr->stmt);
    if (value.missing)
      expr->undefined = "*";
    return value;
  }
  if (first == '\'' || first == '"') {
    const char *end = quote_end(term);
    if (!end)
      fail("unclosed string in %s", expr->start);
    const unsigned char *data = (const unsigned char *)unquote(slice(term, end - term));
    if (strlen((const char *)data) > 4)
      fail("string expression exceeds four bytes: %s", expr->start);
    uint32_t value = 0;
    while (*data)
      value = value * 256 + *data++;
    expr->cursor = end;
    return absolute(value);
  }
  if (isdigit((unsigned char)first) || first == '$' || first == '%' || first == '@') {
    int base = first == '$' ? 16 : first == '%' ? 2 : first == '@' ? 8 : 10;
    const char *digits = term + (base != 10);
    char *end;
    unsigned long long value = strtoull(digits, &end, base);
    if (end == digits || !isxdigit((unsigned char)*digits))
      fail("invalid number in %s", expr->start);
    expr->cursor = end;
    return absolute((uint32_t)value);
  }
  if (symbol_start(first)) {
    const char *end = term + 1;
    while (symbol_end(*end))
      ++end;
    const char *name = change_case(slice(term, end - term), 0);
    Value value = lookup_qmac(expr->module, name);
    if (value.missing)
      expr->undefined = name;
    expr->cursor = end;
    return value;
  }
  fail("expected an expression in %s", expr->start);
  return absolute(0);
}

/* QMAC uses the same priority for AND and OR, above multiplication. */
static Value parse_expression(Expression *expr, int minimum) {
  Value value = expression_term(expr);
  expr->cursor = skip_space(expr->cursor);
  int precedence;
  while ((precedence = priority(expr->cursor)) >= minimum) {
    char op = *expr->cursor;
    expr->cursor += precedence == 4 ? 2 : 1;
    Value right = parse_expression(expr, precedence + 1);
    value = binary_op(op, value, right, expr->start);
  }
  return value;
}

static Value evaluate(const Module *module, const Statement *stmt, const char *text, int required) {
  Expression expr = {module, stmt, text, text, NULL};
  Value value = parse_expression(&expr, 1);
  if (*expr.cursor)
    fail("unexpected text in expression %s", text);
  if (value.missing) {
    if (required || project.strict)
      fail("undefined symbol or address %s", expr.undefined);
    value.number = 0;
  }
  return value;
}

static void define(Module *module, const char *label, Value value, Statement *stmt) {
  if (!*label)
    return;
  if (get(&module->symbols, label))
    fail("duplicate symbol %s", label);
  Symbol *symbol = arena_alloc(1, sizeof(*symbol));
  *symbol = (Symbol){value, stmt};
  put(&module->symbols, label, symbol);
}

static int word_register(const char *text);
static int register_list(const char *text);
static int indirect(const char *text);

static const char *operand_type(Module *module, const char *source) {
  const char *text = change_case(source, 0);
  const char *alias = get(&module->registers, text);
  if (alias)
    text = alias;
  if (*text == '#')
    return "IMMED";
  if (word_register(text))
    return *text == 'd' ? "DREG" : "AREG";
  if (register_list(text))
    return "MULT";
  if (same(text, "usp")) return "USP";
  if (same(text, "sr")) return "SR";
  if (same(text, "ccr")) return "CCR";
  if (indirect(text)) {
    if (*text == '-')
      return "INDDEC";
    return text[strlen(text) - 1] == '+' ? "INDINC" : "IND";
  }
  const char *open = strrchr(text, '(');
  size_t length = strlen(text);
  if (open && length && text[length - 1] == ')') {
    Words regs = split(slice(open + 1, text + length - 1 - (open + 1)), SPLIT_COMMAS, 0);
    if (regs.count && regs.count <= 2) {
      if (same(regs.items[0], "pc"))
        return regs.count == 1 ? "PC" : "PCINDEX";
      if (word_register(regs.items[0]))
        return regs.count == 1 ? "DISPL" : "INDEX";
    }
  }
  return *text ? "EXPR" : "ERROR";
}

static const char *variable(Module *module, Frame *frame, const char *reference) {
  reference = trim(skip_space(reference), reference + strlen(reference));
  const char *name = change_case(reference, 0);
  Words args = {0};
  const char *open = strchr(reference, '(');
  size_t length = strlen(reference);
  if (open && length && reference[length - 1] == ')') {
    name = change_case(slice(reference, open - reference), 0);
    args = split(slice(open + 1, reference + length - 1 - (open + 1)), SPLIT_COMMAS, 0);
  }
  if (same(name, ".otype"))
    return operand_type(module, argument(args, 0));
  if (same(name, ".def")) {
    const char *key = change_case(argument(args, 0), 0);
    return get(&module->variables, key) || (frame && get(&frame->variables, key)) ? "TRUE" : "FALSE";
  }
  if (same(name, ".len") || same(name, ".left") || same(name, ".right") ||
      same(name, ".instr") || same(name, ".ucase")) {
    const char *text = variable(module, frame, argument(args, 0));
    size_t size = strlen(text);
    if (same(name, ".len"))
      return format("%zu", size);
    if (same(name, ".ucase"))
      return change_case(text, 1);
    const char *arg = argument(args, 1);
    if (same(name, ".instr")) {
      const char *match = strstr(text, variable(module, frame, arg));
      return format("%zu", match ? (size_t)(match - text) + 1 : 0);
    }
    int64_t count = number(evaluate(module, NULL, arg, 1));
    if (count <= 0)
      return "";
    if ((uint64_t)count >= size)
      return text;
    return same(name, ".left") ? slice(text, count) : text + size - count;
  }
  if (frame) {
    if (same(name, ".parm")) {
      int64_t index = number(evaluate(module, NULL, argument(args, 0), 1));
      if (index < 1 || (uint64_t)index > frame->args.count)
        fail("macro parameter %" PRId64 " is out of range", index);
      return frame->args.items[index - 1];
    }
    if (same(name, ".lab")) return frame->label;
    if (same(name, ".ext")) return frame->extent;
    if (same(name, ".l")) return format("%04u", frame->serial);
    if (same(name, ".nparms")) return format("%zu", frame->args.count);
    const char *value = get(&frame->variables, name);
    if (value)
      return value;
  }
  const char *value = get(&module->variables, name);
  if (!value)
    fail("undefined macro variable %s", name);
  return value;
}

/* Copy substitutions literally. Only brackets in the source are expanded. */
static const char *substitute(Module *module, Frame *frame, const char **text, unsigned depth) {
  if (depth > MAX_DEPTH)
    fail("macro substitution is nested too deeply");
  const char *first = strchr(*text, '[');
  const char *close = depth ? strchr(*text, ']') : NULL;
  if (!first || (close && close < first)) {
    if (depth && !close)
      fail("unclosed macro substitution");
    const char *end = close ? close : *text + strlen(*text);
    const char *result = slice(*text, end - *text);
    *text = end + (close != NULL);
    return result;
  }
  const char *prefix = slice(*text, first - *text);
  *text = first + 1;
  const char *name = substitute(module, frame, text, depth + 1);
  const char *value = variable(module, frame, name);
  const char *suffix = substitute(module, frame, text, depth);
  return format("%s%s%s", prefix, value, suffix);
}

static const char *strip_comment(const char *text) {
  const char *end = text;
  while (*end && *end != ';')
    end = skip_string(end, 1);
  return slice(text, end - text);
}

static int width(char extent) {
  switch (extent) {
  case 'b': return 1;
  case 'w': case '\0': return 2;
  case 'l': return 4;
  default: fail("invalid data extent .%c", extent);
  }
  return 0;
}

static Group *section_group(const char *name) {
  Group *group = project.first_group;
  while (group && !same(group->name, name))
    group = group->next;
  if (!group) {
    group = arena_alloc(1, sizeof(*group));
    group->name = name;
    group->id = --project.group_count;
    if (project.last_group)
      project.last_group->next = group;
    else
      project.first_group = group;
    project.last_group = group;
  }
  return group;
}

static void select_section(Module *module, const char *name, int common) {
  Group *group = section_group(name);
  if (group->common && group->common != common)
    fail("conflicting section types for %s", name);
  group->common = common;
  /* Modules are expanded in link order, so their contributions are contiguous. */
  if (!group->last || group->last->module != module) {
    Section *section = arena_alloc(1, sizeof(*section));
    section->module = module;
    section->group = group;
    if (group->last)
      group->last->next = section;
    else
      group->first = section;
    group->last = section;
  }
  module->in_offset = 0;
  module->section = group->last;
}

static void append_statement(Section *section, Statement *stmt) {
  if (section->last)
    section->last->next = stmt;
  else
    section->first = stmt;
  section->last = stmt;
}

static void statement(Module *module, Fields parts) {
  Statement *stmt = arena_alloc(1, sizeof(*stmt));
  *stmt = (Statement){.module = module, .site = project.site, .fields = parts,
                      .index = ++module->count, .address = -1,
                      .group = module->section ? module->section->group : NULL};
  const char *op = parts.op;
  if (same(op, "section") || (project.sroff && same(op, "common"))) {
    if (!*parts.args)
      fail("missing SECTION name");
    select_section(module, project.gst_nolink ? "code" : change_case(parts.args, 0),
                   same(op, "common") ? 1 : -1);
  } else if (same(op, "data")) {
    /* DATA describes QDOS job metadata outside the flat image. */
    Value size = evaluate(module, NULL, parts.args, 1);
    if (size.reloc || number(size) < 0)
      fail("DATA requires an absolute, nonnegative size");
  } else if (same(op, "offset")) {
    module->offset = evaluate(module, NULL, parts.args, 1).number;
    module->in_offset = 1;
  } else if (same(op, "equ")) {
    Value value = evaluate(module, module->in_offset ? NULL : stmt, parts.args, 0);
    define(module, parts.label, value.missing ? absolute(0) : value, NULL);
    if (!module->in_offset && strchr(parts.args, '*') && module->section) {
      stmt->fields.op = "";
      append_statement(module->section, stmt);
    }
  } else if (same(op, "reg")) {
    put(&module->registers, parts.label, change_case(parts.args, 0));
  } else if (same(op, "xdef") || same(op, "xref") || same(op, "xref.s") || same(op, "xref.l")) {
    if (project.gst_nolink)
      fail("%s is unavailable with -NOLINK", op);
    Map *map = same(op, "xdef") ? &module->exports : &module->imports;
    Words names = split(change_case(parts.args, 0), SPLIT_COMMAS, 0);
    for (size_t i = 0; i < names.count; ++i) {
      const char *name = names.items[i];
      if (project.sroff && !get(map, name)) {
        SroffName *entry = arena_alloc(1, sizeof(*entry));
        entry->name = name;
        if (map == &module->imports) {
          entry->id = ++module->sroff_import_count;
          put(&module->sroff_imports, name, &entry->id);
        }
        if (module->last_sroff_name)
          module->last_sroff_name->next = entry;
        else
          module->sroff_names = entry;
        module->last_sroff_name = entry;
      }
      put(map, name, op);
    }
  } else if (module->in_offset) {
    int size = starts(op, "ds.") ? width(op[3]) : 0;
    if (size > 1)
      module->offset = (module->offset + 1) & ~1u;
    define(module, parts.label, absolute(module->offset), NULL);
    if (size)
      module->offset += (uint32_t)size * evaluate(module, NULL, parts.args, 1).number;
    else if (*op)
      fail("%s in OFFSET", op);
  } else {
    if (!module->section)
      fail("%s outside a SECTION", *op ? op : parts.label);
    define(module, parts.label, absolute(0), stmt);
    append_statement(module->section, stmt);
  }
}

static const char *matching_input(const char *path) {
  char *match;
  enum filename_result status = resolve_filename(path, &match);
  if (status == FILENAME_AMBIGUOUS)
    fail("ambiguous filename %s", path);
  if (status == FILENAME_NOMEM)
    fail("out of memory resolving %s", path);
  if (!match)
    return NULL;
  const char *result = slice(match, strlen(match));
  free(match);
  return result;
}

static const char *assembled_path(const char *path, const char *name) {
  if (!*path || *name == '/')
    return name;
#ifdef _WIN32
  if (*name == '\\' || (*name && name[1] == ':'))
    return name;
#endif
  return format("%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", name);
}

static const char *last_separator(const char *path) {
  const char *slash = strrchr(path, '/');
#ifdef _WIN32
  const char *backslash = strrchr(path, '\\');
  if (backslash && (!slash || backslash > slash))
    return backslash;
#endif
  return slash;
}

static const char *find_qdos_path(const char *root, const char *part) {
  while (*part) {
    const char *candidate = matching_input(assembled_path(root, part));
    if (candidate)
      return candidate;

    const char *end = strchr(part, '_');
    if (!end)
      break;
    const char *directory = slice(part, end - part);
    const char *lower = assembled_path(root, directory);
    struct stat info;
    root = stat(lower, &info) == 0 && S_ISDIR(info.st_mode)
      ? lower : assembled_path(root, change_case(directory, 1));
    part = end + 1;
  }
  return NULL;
}

static const char *include_in_directory(const char *directory, const char *name) {
  return matching_input(assembled_path(directory, name));
}

static const char *find_include(const char *name, const char *source) {
  const char *slash = last_separator(source);
  const char *parent = slash ? slice(source, slash - source + 1) : "";
  const char *candidate = include_in_directory(parent, name);
  if (candidate)
    return candidate;

  for (size_t i = 0; i < project.includes.count; ++i) {
    candidate = include_in_directory(project.includes.items[i], name);
    if (candidate)
      return candidate;
  }

  /* QDOS paths may spell directory separators as underscores. */
  const char *device = change_case(name, 0);
  if (starts(device, "win") || starts(device, "flp") || starts(device, "ram") || starts(device, "mdv")) {
    const char *rest = device + 3;
    while (isdigit((unsigned char)*rest))
      ++rest;
    if (rest > device + 3 && *rest == '_') {
      ++rest;
      candidate = include_in_directory(parent, rest);
      if (candidate)
        return candidate;
      const char *first = strchr(rest, '_');
      for (size_t i = 0; i < project.includes.count; ++i) {
        const char *root = project.includes.items[i];
        candidate = include_in_directory(root, rest);
        if (candidate)
          return candidate;
        candidate = find_qdos_path(root, rest);
        if (candidate)
          return candidate;

        const char *name_part = last_separator(root);
        name_part = name_part ? name_part + 1 : root;
        if (first && same(change_case(name_part, 0), slice(rest, first - rest))) {
          candidate = find_qdos_path(root, first + 1);
          if (candidate)
            return candidate;
        }
      }
    }
  }
  fail("cannot find include %s", name);
  return NULL;
}

static void expand(Module *, SourceLine *, size_t, Frame *, const char *, unsigned);

static void read_source(Module *module, const char *path, unsigned depth) {
  if (depth > MAX_DEPTH)
    fail("include nesting exceeds %d", MAX_DEPTH);
  FILE *input = fopen(path, "rb");
  if (!input)
    fail("cannot read %s: %s", path, strerror(errno));
  SourceLine *lines = NULL;
  size_t count = 0, capacity = 0;
  size_t length = 0, line_capacity = 256;
  char *buffer = arena_alloc(line_capacity, 1);
  int ch;
  do {
    ch = fgetc(input);
    if (ch == '\r' || ch == '\n' || ch == EOF) {
      if (ch == EOF && !length)
        break;
      if (count == capacity) {
        capacity = capacity ? capacity * 2 : 64;
        SourceLine *new_lines = arena_alloc(capacity, sizeof(*lines));
        if (count)
          memcpy(new_lines, lines, count * sizeof(*lines));
        lines = new_lines;
      }
      lines[count] = (SourceLine){{path, (unsigned)count + 1}, slice(buffer, length)};
      ++count;
      length = 0;
      if (ch == '\r') {
        int next = fgetc(input);
        if (next != '\n' && next != EOF)
          ungetc(next, input);
      }
    } else {
      if (length == line_capacity) {
        line_capacity *= 2;
        char *longer = arena_alloc(line_capacity, 1);
        memcpy(longer, buffer, length);
        buffer = longer;
      }
      buffer[length++] = (char)ch;
    }
  } while (ch != EOF);
  int failed = ferror(input);
  if (fclose(input) || failed)
    fail("cannot read %s", path);
  expand(module, lines, count, NULL, path, depth);
}

static size_t define_macro(Module *module, Fields parts, SourceLine *lines, size_t start, size_t end) {
  Macro *macro = arena_alloc(1, sizeof(*macro));
  macro->parameters = split(change_case(parts.args, 0), SPLIT_SPACES, 0);
  macro->body = lines + start;
  for (size_t i = start; i < end; ++i) {
    Fields line = fields(lines[i].text);
    if (same(line.op, "maclab"))
      put(&macro->labels, line.label, &lines[i]);
    if (same(line.op, "endm")) {
      macro->count = i - start;
      put(&module->macros, parts.label, macro);
      return i + 1;
    }
  }
  fail("missing ENDM");
  return 0;
}

static const char *continuation(const char *args) {
  for (const char *p = args; *p; p = skip_string(p, 1)) {
    if (*p == '\\' && (p == args || p[-1] == ',' || isspace((unsigned char)p[-1])) &&
        (!p[1] || isspace((unsigned char)p[1])))
      return p;
  }
  return NULL;
}

static int comparison(int sign, const char *op) {
  if (same(op, "=")) return !sign;
  if (same(op, "<>") || same(op, "~=")) return sign != 0;
  if (same(op, "<")) return sign < 0;
  if (same(op, ">")) return sign > 0;
  if (same(op, "<=")) return sign <= 0;
  if (same(op, ">=")) return sign >= 0;
  fail("invalid comparison %s", op);
  return 0;
}

static const char *jump_target(Module *module, Fields parts) {
  Words args = split(parts.args, SPLIT_SPACES, 1);
  if (same(parts.op, "goto"))
    return argument(args, 0);
  if (!(args.count == 4 || (args.count == 5 && same(change_case(args.items[3], 0), "goto"))))
    fail("invalid conditional assembly operands %s", parts.args);
  int sign;
  if (same(parts.op, "ifnum")) {
    Value a = evaluate(module, NULL, args.items[0], 0);
    Value b = evaluate(module, NULL, args.items[2], 0);
    /* Location-dependent assertions are checked after layout settles. */
    if (a.missing || b.missing)
      return args.items[args.count - 1];
    sign = (number(a) > number(b)) - (number(a) < number(b));
  } else {
    sign = strcmp(macro_string(args.items[0]), macro_string(args.items[2]));
  }
  return comparison(sign, args.items[1]) ? args.items[args.count - 1] : NULL;
}

static void expand(Module *module, SourceLine *lines, size_t count, Frame *frame,
                   const char *source, unsigned depth) {
  if (depth > MAX_DEPTH)
    fail("macro or include nesting exceeds %d", MAX_DEPTH);
  unsigned generation_depth = 0, skipped_depth = 0;
  for (size_t index = 0, steps = 0; index < count;) {
    SourceLine line = lines[index++];
    project.site = line.site;
    project.source_text = line.text;
    if (++steps > 1000000)
      fail("macro expansion did not terminate");
    const char *raw = skip_space(line.text);
    if (!*raw || *raw == '*' || *raw == ';')
      continue;
    Fields literal = fields(line.text);
    if (same(literal.op, "endgen")) {
      if (!generation_depth)
        fail("ENDGEN without GENIF");
      if (generation_depth == skipped_depth)
        skipped_depth = 0;
      --generation_depth;
      continue;
    }
    if (skipped_depth) {
      if (same(literal.op, "genif"))
        ++generation_depth;
      continue;
    }
    raw = strip_comment(line.text);
    Fields parts = fields(substitute(module, frame, &raw, 0));
    const char *op = parts.op;
    const char *extent = "";
    const Macro *macro = get(&module->macros, op);
    const char *dot = strrchr(op, '.');
    if (!macro && dot) {
      macro = get(&module->macros, slice(op, dot - op));
      extent = change_case(dot + 1, 1);
    }
    if (same(op, "genif")) {
      ++generation_depth;
      Words terms = split(parts.args, SPLIT_SPACES, 1);
      Value left = evaluate(module, NULL, argument(terms, 0), 1);
      Value right = evaluate(module, NULL, argument(terms, 2), 1);
      int sign = (number(left) > number(right)) - (number(left) < number(right));
      if (!comparison(sign, argument(terms, 1)))
        skipped_depth = generation_depth;
    } else if (same(op, "macro")) {
      index = define_macro(module, parts, lines, index, count);
    } else if (macro) {
      const char *tail;
      while ((tail = continuation(parts.args))) {
        if (index == count)
          fail("missing macro continuation");
        const char *more = strip_comment(skip_space(lines[index++].text));
        const char *expanded = substitute(module, frame, &more, 0);
        parts.args = format("%.*s %s", (int)(tail - parts.args), parts.args, expanded);
      }
      Frame call = {.macro = macro, .args = split(parts.args, SPLIT_MACRO, 1), .label = parts.label,
                    .extent = extent, .serial = ++module->serial};
      for (size_t i = 0; i < call.args.count; ++i)
        call.args.items[i] = macro_string(call.args.items[i]);
      for (size_t i = 0; i < macro->parameters.count; ++i)
        put(&call.variables, macro->parameters.items[i], i < call.args.count ? call.args.items[i] : "");
      expand(module, macro->body, macro->count, &call, source, depth + 1);
    } else if (same(op, "local") && frame) {
      Words names = split(change_case(parts.args, 0), SPLIT_SPACES, 1);
      for (size_t i = 0; i < names.count; ++i)
        put(&frame->variables, names.items[i], "");
    } else if (same(op, "setnum") || same(op, "setstr")) {
      Map *scope = frame && get(&frame->variables, parts.label) ? &frame->variables : &module->variables;
      const char *word = *parts.args == '{'
        ? slice(parts.args, skip_string(parts.args, 1) - parts.args) : operand_field(parts.args);
      const char *value = same(op, "setnum")
        ? format("%" PRId64, number(evaluate(module, NULL, word, 1))) : macro_string(word);
      put(scope, parts.label, value);
    } else if (same(op, "ifnum") || same(op, "ifstr") || same(op, "goto")) {
      const char *target = jump_target(module, parts);
      if (target) {
        const char *label = change_case(target, 0);
        const SourceLine *destination = frame ? get(&frame->macro->labels, label) : NULL;
        if (!destination)
          fail("unknown macro label %s", label);
        index = (size_t)(destination - lines) + 1;
      }
    } else if (same(op, "include")) {
      const char *name = operand_field(parts.args);
      read_source(module, find_include(quoted(name) ? unquote(name) : name, source), depth + 1);
    } else if (same(op, "list") || same(op, "nolist") || same(op, "expand") ||
               same(op, "noexpand") || same(op, "maclab") || same(op, "page") || same(op, "title")) {
      continue;
    } else if (same(op, "end")) {
      break;
    } else if (same(op, "error") || same(op, "warning")) {
      if (project.strict) {
        if (same(op, "error"))
          fail("%s", parts.args);
        fprintf(stderr, "%s:%u: warning: %s\n", line.site.path, line.site.line, parts.args);
        if (project.listing_stream)
          fprintf(project.listing_stream, "%s:%u: warning: %s\n", line.site.path, line.site.line, parts.args);
      }
    } else {
      if (project.sroff && same(op, "comment"))
        parts.args = trim(parts.args, parts.args + strlen(parts.args));
      else
        parts.args = operand_field(parts.args);
      statement(module, parts);
    }
  }
  if (generation_depth)
    fail("missing ENDGEN");
}

void qmac_diagnostic(int line) {
  if (line > 0 && (size_t)line <= project.origin_count) {
    const Statement *stmt = project.origins[line - 1].statement;
    if (stmt) {
      fprintf(stderr, "%s:%u: ", stmt->site.path, stmt->site.line);
      return;
    }
  }
  fprintf(stderr, "lowered line %d: ", line);
}

void qmac_position(int line, long address) {
  if (line > 0 && (size_t)line <= project.origin_count) {
    Origin origin = project.origins[line - 1];
    if (origin.group) {
      if (origin.marker)
        origin.group->start = address;
      else
        origin.group->end = address;
    } else if (origin.marker) {
      origin.statement->address = address;
    }
  }
}

void qmac_list_error(int line, const char *message) {
  FILE *listing = project.listing_stream;
  if (!listing)
    return;
  const Statement *stmt = line > 0 && (size_t)line <= project.origin_count
    ? project.origins[line - 1].statement : NULL;
  if (stmt) {
    fprintf(listing, "%s:%u: error: %s\n  %s %s %s\n", stmt->site.path, stmt->site.line,
            message, stmt->fields.label, stmt->fields.op, stmt->fields.args);
  } else {
    fprintf(listing, "error: %s\n", message);
  }
}

static void emit(Statement *stmt, int marker, const char *code) {
  if (project.origin_count == project.origin_capacity) {
    size_t capacity = project.origin_capacity ? project.origin_capacity * 2 : 256;
    Origin *origins = realloc(project.origins, capacity * sizeof(*origins));
    if (!origins)
      fail("out of memory");
    project.origins = origins;
    project.origin_capacity = capacity;
  }
  project.origins[project.origin_count++] = (Origin){.statement = stmt, .marker = marker};
  if (fprintf(project.lowered, "%s\n", code) < 0)
    fail("cannot write lowered instruction stream");
}

void qmac_line_end(int line, long address) {
  if (line > 0 && (size_t)line <= project.origin_count) {
    Statement *stmt = project.origins[line - 1].statement;
    if (stmt) {
      stmt->end = address;
      if (project.sroff && project.strict && project.origins[line - 1].marker)
        for (unsigned i = 0; i < 2; ++i)
          if (stmt->operands[i].value.terms && !stmt->operands[i].emitted) {
            project.site = stmt->site;
            fail("operand #%u cannot be relocated in %s", i + 1, stmt->fields.op);
          }
    }
  }
}

static void add_fixup(Statement *stmt, Value value, unsigned width, long offset, int pc_relative, long pc_base) {
  if (!value.terms && !pc_relative)
    return;
  Fixup *fixup = arena_alloc(1, sizeof(*fixup));
  *fixup = (Fixup){.terms = value.terms, .number = value.number, .offset = offset,
                   .width = width, .pc_relative = pc_relative, .pc_base = pc_base};
  if (stmt->last_fixup)
    stmt->last_fixup->next = fixup;
  else
    stmt->fixups = fixup;
  stmt->last_fixup = fixup;
}

void qmac_instruction_field(int line, int operand, int size, long address, int pc_adjust) {
  if (!project.sroff || line <= 0 || (size_t)line > project.origin_count)
    return;
  Statement *stmt = project.origins[line - 1].statement;
  if (!stmt)
    return;
  OperandReloc reloc = stmt->operands[operand];
  stmt->operands[operand].emitted = 1;
  add_fixup(stmt, reloc.value, size, address - stmt->address, reloc.pc_relative,
            address + pc_adjust);
}

static Value operand_value(const Statement *stmt, const char *source) {
  return evaluate(stmt->module, stmt, source, 0);
}

static int word_register(const char *text) {
  return same(text, "sp") || ((*text == 'a' || *text == 'd') &&
         text[1] >= '0' && text[1] <= '7' && !text[2]);
}

static int register_list(const char *text) {
  const char *separator;
  do {
    separator = text + strcspn(text, "-/");
    if (!word_register(slice(text, separator - text)))
      return 0;
    text = separator + 1;
  } while (*separator);
  return 1;
}

static int indirect(const char *text) {
  if (*text == '-')
    ++text;
  if (*text != '(')
    return 0;
  const char *end = strchr(text, ')');
  return end && (!end[1] || same(end + 1, "+")) && word_register(slice(text + 1, end - text - 1));
}

static int branch_name(const char *text) {
  static const char *const names[] = {"bra", "bsr", "bhi", "bls", "bcc", "bcs", "bhs",
    "blo", "bne", "beq", "bvc", "bvs", "bpl", "bmi", "bge", "blt", "bgt", "ble"};
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
    if (same(text, names[i]))
      return 1;
  return 0;
}

static int64_t statement_address(const Statement *stmt) {
  long address = previous_address(stmt);
  return address < 0 ? 0 : address;
}

static const char *lower_operand(Statement *stmt, const char *source, int offset, unsigned slot) {
  const char *lower = change_case(source, 0);
  const char *alias = get(&stmt->module->registers, lower);
  if (alias)
    lower = alias;
  if (register_list(lower) || indirect(lower) || same(lower, "usp") ||
      same(lower, "sr") || same(lower, "ccr"))
    return lower;
  if (*lower == '#') {
    Value value = operand_value(stmt, source + 1);
    stmt->operands[slot].value = value;
    return format("#%" PRId64, value.terms ? INT64_C(128) : number(value));
  }
  const char *open = strrchr(lower, '(');
  size_t length = strlen(lower);
  if (open && lower[length - 1] == ')') {
    Words registers = split(slice(open + 1, lower + length - 1 - (open + 1)), SPLIT_COMMAS, 0);
    if (registers.count && registers.count <= 2) {
      const char *base = registers.items[0];
      int pc = same(base, "pc");
      if (pc || word_register(base)) {
        const char *index = registers.count == 2 ? registers.items[1] : NULL;
        Value value = open == lower ? absolute(0) : operand_value(stmt, slice(source, open - lower));
        stmt->operands[slot] = (OperandReloc){.value = value, .pc_relative = pc && (value.reloc || value.terms)};
        if (!pc && !index && !value.number && !value.reloc && !value.terms && !starts(stmt->fields.op, "movep"))
          return format("(%s)", base);
        int64_t displacement = number(value);
        if (pc && value.reloc)
          displacement -= statement_address(stmt) + offset;
        return format("%" PRId64 "(%s%s%s)", displacement, base, index ? "," : "", index ? index : "");
      }
    }
  }
  Value value = operand_value(stmt, source);
  stmt->operands[slot].value = value;
  int short_absolute = 0;
  for (const char *p = lower; *p;) {
    if (*p == '$') {
      while (isxdigit((unsigned char)*++p))
        continue;
    } else if (symbol_start(*p)) {
      const char *end = p + 1;
      while (symbol_end(*end))
        ++end;
      const char *type = get(&stmt->module->imports, slice(p, end - p));
      if (type && same(type, "xref.l"))
        return format(":%" PRId64, number(value));
      if (type && same(type, "xref.s"))
        short_absolute = 1;
      p = end;
    } else {
      ++p;
    }
  }
  if (short_absolute)
    return format("%d", (int)((value.number + 32768u) & 65535u) - 32768);
  if (value.reloc == 1) {
    stmt->operands[slot].pc_relative = 1;
    return format("%" PRId64 "(pc)", number(value) - statement_address(stmt) - offset);
  }
  return format(value.terms ? ":%" PRId64 : "%" PRId64, number(value));
}

static void data_statement(Statement *stmt, const char *base, char extent, Words args) {
  int size = width(extent);
  if (same(base, "ds")) {
    int64_t count = number(operand_value(stmt, argument(args, 0)));
    if (count < 0 || count > LONG_MAX / size)
      fail("invalid storage count");
    emit(stmt, 1, count ? format(".ds.b %" PRId64, count * size) : "");
    return;
  }

  int64_t count = 1;
  size_t first = 0;
  int block = same(base, "dcb");
  if (block) {
    count = number(operand_value(stmt, argument(args, 0)));
    if (!project.strict && count < 0)
      count = 0;
    if (count < 0 || count > 0x1000000)
      fail("invalid block count");
    first = 1;
  }
  if (args.count <= first || (block && args.count != 2))
    fail("invalid %s operands", base);

  /* One copy of the pattern, with strings padded to the selected extent. */
  size_t length = 0;
  unsigned char *pattern = arena_alloc(strlen(stmt->fields.args) + args.count * (size_t)size, 1);
  for (size_t i = first; i < args.count; ++i) {
    const char *arg = args.items[i];
    if (!block && quoted(arg)) {
      const char *text = unquote(arg);
      size_t bytes = strlen(text);
      memcpy(pattern + length, text, bytes);
      length += (bytes + size - 1) / size * size;
    } else {
      Value value = operand_value(stmt, arg);
      if (value.terms && block) {
        for (int64_t repeat = 0; repeat < count; ++repeat)
          add_fixup(stmt, value, size, (long)(repeat * size), 0, 0);
      } else {
        add_fixup(stmt, value, size, (long)length, 0, 0);
      }
      for (int byte = size - 1; byte >= 0; --byte)
        pattern[length++] = (unsigned char)(value.number >> (8 * byte));
    }
  }

  size_t remaining = length * (size_t)count;
  if (!remaining) {
    emit(stmt, 1, "");
    return;
  }
  size_t index = 0;
  int marker = 1;
  while (remaining) {
    char line[sizeof(".dc.b ") + 48 * 4] = ".dc.b ";
    char *end = line + strlen(line);
    size_t chunk = remaining < 48 ? remaining : 48;
    for (size_t i = 0; i < chunk; ++i) {
      end += sprintf(end, "%s%u", i ? "," : "", (unsigned)pattern[index]);
      if (++index == length)
        index = 0;
    }
    emit(stmt, marker, line);
    marker = 0;
    remaining -= chunk;
  }
}

static void lower_statement(Statement *stmt) {
  const char *op = stmt->fields.op;
  if (!*op || same(op, "comment") || same(op, "rts") || same(op, "rte") || same(op, "rtr") ||
      same(op, "nop") || same(op, "reset") || same(op, "illegal") || same(op, "trapv")) {
    emit(stmt, 1, same(op, "comment") ? "" : op);
    return;
  }

  const char *dot = strchr(op, '.');
  const char *base = dot ? slice(op, dot - op) : op;
  char extent = dot ? dot[1] : '\0';
  Words args = split(stmt->fields.args, SPLIT_COMMAS, 1);
  if (same(base, "dc") || same(base, "dcb") || same(base, "ds")) {
    data_statement(stmt, base, extent, args);
    return;
  }

  if (args.count > 2)
    fail("too many instruction operands");
  int branch = branch_name(base);
  if (branch || starts(base, "db")) {
    if (!args.count)
      fail("missing branch target");
    size_t last = args.count - 1;
    const char *operand = args.items[last];
    size_t length = strlen(operand);
    int explicit_pc = length >= 4 && same(change_case(operand + length - 4, 0), "(pc)");
    if (explicit_pc)
      operand = slice(operand, length - 4);
    Value value = *operand ? operand_value(stmt, operand) : absolute(0);
    int64_t target = number(value);
    if (explicit_pc && !value.reloc)
      target += statement_address(stmt) + 2;
    int64_t displacement = target - statement_address(stmt) - 2;
    int local = !value.terms || (value.terms->id == stmt->group->id &&
                value.terms->coefficient == 1 && !value.terms->next);
    int short_branch = branch && (extent == 's' ||
      (!extent && local && displacement >= -128 && displacement < -2));
    if (project.strict && local) {
      if (short_branch && (displacement < -128 || displacement > 127 || !displacement))
        fail("invalid short branch displacement %" PRId64, displacement);
      if (!short_branch && (displacement < -32768 || displacement > 32767))
        fail("branch displacement out of range: %" PRId64, displacement);
    }
    if (branch)
      op = format("%s.%c", base, short_branch ? 'b' : 'w');
    if (!branch && args.count == 2)
      args.items[0] = lower_operand(stmt, args.items[0], 2, 0);
    stmt->operands[last] = (OperandReloc){.value = value, .pc_relative = !explicit_pc || value.reloc || value.terms};
    args.items[last] = format("%" PRId64 "(pc)", target);
  } else {
    if (same(base, "exg")) {
      op = base;
      if (args.count == 2) {
        const char *first = change_case(args.items[0], 0), *second = change_case(args.items[1], 0);
        if ((*first == 'a' || same(first, "sp")) && (*second == 'a' || same(second, "sp"))) {
          args.items[0] = second;
          args.items[1] = first;
        }
      }
    }

    int immediate = args.count && args.items[0][0] == '#';
    if (immediate && args.count == 2) {
      const char *dest = change_case(args.items[1], 0);
      Value immediate_value = operand_value(stmt, args.items[0] + 1);
      int64_t value = immediate_value.terms ? 128 : number(immediate_value);
      if (immediate_value.terms && (same(base, "addq") || same(base, "subq")))
        fail("%s requires an absolute immediate operand", base);
      if (same(base, "moveq") && immediate_value.terms) {
        /* MOVEQ embeds the relocatable byte in the low half of the opcode. */
        add_fixup(stmt, immediate_value, 1, 1, 0, 0);
        args.items[0] = "#0";
      } else if (same(base, "moveq") && value >= 128 && value <= 255)
        args.items[0] = format("#%" PRId64, value - 256);
      if (*dest == 'd' && word_register(dest) &&
          (same(base, "and") || same(base, "or") || same(base, "cmp") ||
           ((same(base, "add") || same(base, "sub")) && (value < 1 || value > 8))))
        op = format("%si%s", base, dot ? dot : "");
      if (!project.strict && (same(base, "addq") || same(base, "subq")) && (value < 1 || value > 8))
        args.items[0] = "#1";
    }
    if (same(op, "move") && args.count == 2) {
      int usp = same(change_case(args.items[0], 0), "usp") || same(change_case(args.items[1], 0), "usp");
      op = usp ? "move.l" : "move.w";
    }

    int movem = same(base, "movem");
    int offset = 2 + (movem || immediate ? (immediate && extent == 'l' ? 4 : 2) : 0);
    for (size_t i = 0; i < args.count; ++i)
      args.items[i] = lower_operand(stmt, args.items[i], i || movem ? offset : 2, (unsigned)i);
  }

  const char *line = op;
  for (size_t i = 0; i < args.count; ++i)
    line = format("%s%c%s", line, i ? ',' : ' ', args.items[i]);
  emit(stmt, 1, line);
}

static void lower(void) {
  for (Group *group = project.first_group; group; group = group->next) {
    for (Section *section = group->first; section; section = section->next) {
      emit(NULL, 0, ".even");
      if (project.sroff) {
        emit(NULL, 1, "");
        project.origins[project.origin_count - 1].group = group;
      }
      for (Statement *stmt = section->first; stmt; stmt = stmt->next) {
        project.site = stmt->site;
        project.source_text = project.listing_stream
          ? format("%s %s %s", stmt->fields.label, stmt->fields.op, stmt->fields.args) : NULL;
        const char *op = stmt->fields.op;
        if (*op && !same(op, "comment") && !same(op, "dc.b") && !same(op, "ds.b") && !same(op, "dcb.b"))
          emit(stmt, 0, ".even");
        lower_statement(stmt);
      }
      if (project.sroff) {
        emit(NULL, 0, "");
        project.origins[project.origin_count - 1].group = group;
      }
    }
  }
  project.site = (Site){0};
}

static int equal_value(Value a, Value b) {
  return a.number == b.number && a.reloc == b.reloc && a.missing == b.missing;
}

static int collect_exports(void) {
  project.source_text = NULL;
  int stable = 1;
  for (size_t i = 0; i < project.sources.count; ++i) {
    Module *module = &project.modules[i];
    project.site = (Site){module->path, 1};
    for (size_t bucket = 0; bucket < MAP_BUCKETS; ++bucket) {
      for (Entry *entry = module->exports.buckets[bucket]; entry; entry = entry->next) {
        const char *name = entry->key;
        if (get(&project.exports, name))
          fail("duplicate export %s", name);
        Value *value = arena_alloc(1, sizeof(*value));
        *value = lookup_qmac(module, name);
        if (value->missing && project.strict)
          fail("undefined export %s", name);
        if (value->missing)
          *value = (Value){.reloc = 1};
        const Value *previous = get(&project.previous_exports, name);
        if (!previous || !equal_value(*previous, *value))
          stable = 0;
        put(&project.exports, name, value);
      }
    }
  }
  for (size_t bucket = 0; bucket < MAP_BUCKETS; ++bucket)
    for (Entry *entry = project.previous_exports.buckets[bucket]; entry; entry = entry->next)
      if (!get(&project.exports, entry->key))
        stable = 0;
  project.site = (Site){0};
  return stable;
}

static int collect_addresses(void) {
  for (size_t i = 0; i < project.sources.count; ++i) {
    Module *module = &project.modules[i];
    module->addresses = arena_alloc(module->count + 1, sizeof(*module->addresses));
    for (size_t j = 0; j <= module->count; ++j)
      module->addresses[j] = -1;
  }
  for (size_t i = 0; i < project.origin_count; ++i) {
    Origin origin = project.origins[i];
    if (origin.marker && origin.statement)
      origin.statement->module->addresses[origin.statement->index] = origin.statement->address;
  }
  if (!project.previous_modules)
    return 0;
  for (size_t i = 0; i < project.sources.count; ++i) {
    const Module *before = &project.previous_modules[i], *after = &project.modules[i];
    if (before->count != after->count ||
        memcmp(before->addresses, after->addresses, (after->count + 1) * sizeof(*after->addresses)))
      return 0;
  }
  return 1;
}

static FILE *temporary(void) {
  FILE *stream = tmpfile();
  if (!stream)
    fail("cannot create temporary stream: %s", strerror(errno));
  return stream;
}

static FILE *assemble(void) {
  extern int Optimize;
  Optimize = 0;
  ArenaBlock *previous_arena = NULL;
  for (int iteration = 0; iteration < MAX_PASSES; ++iteration) {
    project.modules = arena_alloc(project.sources.count, sizeof(*project.modules));
    project.first_group = project.last_group = NULL;
    project.group_count = 0;
    project.exports = (Map){0};
    for (size_t i = 0; i < project.section_order.count; ++i)
      section_group(project.section_order.items[i]);
    for (size_t i = 0; i < project.sources.count; ++i) {
      Module *module = &project.modules[i];
      module->path = project.sources.items[i];
      module->index = i;
      read_source(module, module->path, 0);
    }
    int stable_exports = collect_exports();
    project.origin_count = 0;
    project.lowered = temporary();
    lower();
    if (fflush(project.lowered) || fseek(project.lowered, 0, SEEK_SET))
      fail("cannot rewind lowered instructions");
    reset_qmac_input(project.lowered);
    qmac_output = temporary();
    aspass1();
    if (fclose(project.lowered))
      fail("cannot close lowered instruction stream");
    int stable_layout = collect_addresses();

    /* Use the last layout to resolve label expressions, then validate it. */
    free_arena(previous_arena);
    if (stable_exports && stable_layout && project.strict) {
      project.previous_modules = project.modules;
      return qmac_output;
    }
    if (stable_exports && stable_layout)
      project.strict = 1;
    if (fclose(qmac_output))
      fail("cannot close intermediate binary");
    qmac_output = NULL;
    previous_arena = project.arena;
    project.arena = NULL;
    project.previous_modules = project.modules;
    project.previous_exports = project.exports;
  }
  fail("binary layout did not converge");
  return NULL;
}

static void write_image(FILE *image) {
  extern char *ofile;
  if (fflush(image))
    fail("cannot flush encoded binary");
  long end = ftell(image);
  if (end < 0 || fseek(image, 0, SEEK_SET))
    fail("cannot rewind encoded binary");
  size_t length = (size_t)end;
  if (project.pad && length > project.size)
    fail("binary is %zu bytes and exceeds requested size %zu", length, project.size);
  FILE *output = fopen(project.output, "wb");
  if (!output)
    fail("cannot write %s: %s", project.output, strerror(errno));
  ofile = (char *)project.output;
  unsigned char buffer[4096];
  size_t count;
  while ((count = fread(buffer, 1, sizeof(buffer), image)) != 0)
    if (fwrite(buffer, 1, count, output) != count)
      fail("cannot write %s", project.output);
  if (ferror(image))
    fail("cannot read encoded binary");
  memset(buffer, 0, sizeof(buffer));
  for (size_t remaining = project.pad ? project.size - length : 0; remaining; remaining -= count) {
    count = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    if (fwrite(buffer, 1, count, output) != count)
      fail("cannot pad %s", project.output);
  }
  if (fclose(output))
    fail("cannot close %s", project.output);
  ofile = NULL;
}

/* GST SROFF byte stream and relocation records. */
static void sroff_byte(FILE *output, unsigned byte) {
  if (fputc(byte & 0xff, output) == EOF)
    fail("cannot write SROFF record");
}

static void sroff_integer(FILE *output, uint32_t value, int size, int escape) {
  for (int byte = size - 1; byte >= 0; --byte) {
    unsigned octet = (value >> (8 * byte)) & 0xff;
    sroff_byte(output, octet);
    if (escape && octet == 0xfb)
      sroff_byte(output, octet);
  }
}

static void sroff_record(FILE *output, unsigned code) {
  sroff_byte(output, 0xfb);
  sroff_byte(output, code);
}

static void sroff_string(FILE *output, const char *text) {
  size_t length = strlen(text);
  if (length > 255)
    fail("SROFF name or comment exceeds 255 bytes");
  sroff_byte(output, (unsigned)length);
  if (fwrite(text, 1, length, output) != length)
    fail("cannot write SROFF string");
}

static void sroff_define(FILE *output, int id, const char *name) {
  sroff_record(output, 0x10);
  sroff_integer(output, (uint32_t)id, 2, 0);
  sroff_string(output, change_case(name, 1));
}

static long section_start(int id) {
  for (Group *group = project.first_group; group; group = group->next)
    if (group->id == id)
      return group->start;
  fail("unknown relocation section %d", id);
  return 0;
}

static uint32_t section_constant(uint32_t value, const RelocTerm *terms) {
  for (const RelocTerm *term = terms; term; term = term->next)
    if (term->id < 0)
      value -= (uint32_t)term->coefficient * (uint32_t)section_start(term->id);
  return value;
}

static uint32_t fixup_value(const Statement *stmt, const Fixup *fixup, const RelocTerm **terms) {
  *terms = fixup->terms;
  uint32_t value = section_constant(fixup->number, *terms);
  if (fixup->pc_relative) {
    *terms = add_term(*terms, stmt->group->id, -1);
    value -= (uint32_t)(fixup->pc_base - stmt->group->start);
  }
  return value;
}

static void write_fixup(FILE *output, const Statement *stmt, const Fixup *fixup) {
  const RelocTerm *terms;
  uint32_t value = fixup_value(stmt, fixup, &terms);
  if (!terms) {
    int64_t displacement = number(absolute(value));
    if (fixup->pc_relative && ((fixup->width == 1 && (displacement < -128 || displacement > 127)) ||
        (fixup->width == 2 && (displacement < -32768 || displacement > 32767))))
      fail("PC-relative displacement out of range: %" PRId64, displacement);
    sroff_integer(output, value, fixup->width, 1);
    return;
  }

  sroff_record(output, 7);
  sroff_integer(output, value, 4, 0);
  sroff_byte(output, fixup->width | (fixup->pc_relative ? 8 : 0));
  for (const RelocTerm *term = terms; term; term = term->next) {
    int count = term->coefficient;
    while (count) {
      sroff_byte(output, count > 0 ? '+' : '-');
      sroff_integer(output, (uint32_t)term->id, 2, 0);
      count += count > 0 ? -1 : 1;
    }
  }
  sroff_byte(output, 0xfb);
}

static int image_byte(FILE *image) {
  int value = fgetc(image);
  if (value == EOF)
    fail("cannot read encoded image");
  return value;
}

static void emit_bytes(FILE *output, FILE *image, long count) {
  while (count--)
    sroff_integer(output, (unsigned)image_byte(image), 1, 1);
}

static int source_suffix(const char *name);

static FILE *write_sroff(FILE *image) {
  const Module *module = project.modules;
  FILE *output = temporary();
  const char *basename = last_separator(module->path);
  basename = basename ? basename + 1 : module->path;
  size_t length = strlen(basename);
  if (source_suffix(basename))
    length -= 4;
  const char *lower = change_case(basename, 0);
  if (starts(lower, "flp") || starts(lower, "mdv") ||
      starts(lower, "win") || starts(lower, "ram")) {
    const char *device = lower + 3, *end = device;
    while (isdigit((unsigned char)*end))
      ++end;
    if (end != device && *end == '_' && (size_t)(end + 1 - lower) < length) {
      basename += end + 1 - lower;
      length -= end + 1 - lower;
    }
  }
  sroff_record(output, 1);
  sroff_string(output, slice(basename, length));

  for (Group *group = project.first_group; group; group = group->next)
    sroff_define(output, group->id, group->name);
  for (const SroffName *name = module->sroff_names; name; name = name->next) {
    if (name->id) {
      sroff_define(output, (int)name->id, name->name);
      continue;
    }
    Value value = lookup_qmac(module, name->name);
    if (value.missing || (value.terms && (value.terms->id >= 0 ||
        value.terms->coefficient != 1 || value.terms->next)))
      fail("invalid SROFF export %s", name->name);
    sroff_record(output, 6);
    sroff_string(output, change_case(name->name, 1));
    sroff_integer(output, section_constant(value.number, value.terms), 4, 0);
    sroff_integer(output, value.terms ? (uint32_t)value.terms->id : 0, 2, 0);
  }

  for (Group *group = project.first_group; group; group = group->next) {
    sroff_record(output, group->common == 1 ? 0x12 : 4);
    sroff_integer(output, (uint32_t)group->id, 2, 0);
    if (fseek(image, group->start, SEEK_SET))
      fail("cannot seek to encoded section");
    long cursor = group->start;
    for (Statement *stmt = group->first->first; stmt; stmt = stmt->next) {
      project.site = stmt->site;
      project.source_text = project.listing_stream
        ? format("%s %s %s", stmt->fields.label, stmt->fields.op, stmt->fields.args) : NULL;
      if (same(stmt->fields.op, "comment")) {
        emit_bytes(output, image, stmt->address - cursor);
        cursor = stmt->address;
        sroff_record(output, 2);
        sroff_string(output, stmt->fields.args);
      }
      for (const Fixup *fixup = stmt->fixups; fixup; fixup = fixup->next) {
        long address = stmt->address + fixup->offset;
        if (address < cursor || address + (long)fixup->width > stmt->end)
          fail("overlapping or misplaced relocation");
        emit_bytes(output, image, address - cursor);
        write_fixup(output, stmt, fixup);
        cursor = address + (long)fixup->width;
        if (fseek(image, cursor, SEEK_SET))
          fail("cannot seek past relocation");
      }
    }
    emit_bytes(output, image, group->end - cursor);
  }
  sroff_record(output, 0x13);
  project.site = (Site){0};
  return output;
}

static int compare_symbols(const void *left, const void *right) {
  const Entry *a = *(const Entry *const *)left, *b = *(const Entry *const *)right;
  return strcmp(a->key, b->key);
}

static void list_symbols(FILE *listing, const Module *module) {
  size_t count = 0;
  for (size_t bucket = 0; bucket < MAP_BUCKETS; ++bucket)
    for (const Entry *entry = module->symbols.buckets[bucket]; entry; entry = entry->next)
      ++count;
  const Entry **entries = arena_alloc(count, sizeof(*entries));
  size_t index = 0;
  for (size_t bucket = 0; bucket < MAP_BUCKETS; ++bucket)
    for (const Entry *entry = module->symbols.buckets[bucket]; entry; entry = entry->next)
      entries[index++] = entry;
  qsort(entries, count, sizeof(*entries), compare_symbols);
  fprintf(listing, "\nSYMBOLS %s\n", module->path);
  for (size_t i = 0; i < count; ++i) {
    Value value = lookup_qmac(module, entries[i]->key);
    if (!value.missing) {
      const char *section = "";
      if (project.sroff && value.terms) {
        if (value.terms->next || value.terms->id >= 0 || value.terms->coefficient != 1) {
          fprintf(listing, "         %-32s relocatable expression\n", entries[i]->key);
          continue;
        }
        for (Group *group = project.first_group; group; group = group->next)
          if (group->id == value.terms->id)
            section = group->name;
        value.number = section_constant(value.number, value.terms);
      }
      fprintf(listing, "%08" PRIx32 " %-32s %s\n", value.number, entries[i]->key, section);
    }
  }
}

static void write_listing(FILE *image) {
  FILE *listing = project.listing_stream;
  if (!listing)
    return;
  if (!project.errors_only) {
    fputs("Address   Bytes                    Source (R = relocation field)\n", listing);
    for (Group *group = project.first_group; group; group = group->next) {
      fprintf(listing, "\nSECTION %s\n", group->name);
      for (Section *section = group->first; section; section = section->next) {
        for (Statement *stmt = section->first; stmt; stmt = stmt->next) {
          if (fseek(image, stmt->address, SEEK_SET))
            fail("cannot seek to listing bytes");
          long address = stmt->address;
          int first = 1, unresolved = 0;
          const Fixup *fixup = stmt->fixups;
          const RelocTerm *terms = NULL;
          uint32_t value = fixup ? fixup_value(stmt, fixup, &terms) : 0;
          for (const Fixup *field = fixup; field; field = field->next) {
            const RelocTerm *remaining;
            fixup_value(stmt, field, &remaining);
            if (remaining)
              unresolved = 1;
          }
          do {
            fprintf(listing, "%08lx  ", (unsigned long)(address - (project.sroff ? group->start : 0)));
            for (int byte = 0; byte < 8; ++byte)
              if (address < stmt->end) {
                unsigned octet = (unsigned)image_byte(image);
                if (fixup && address >= stmt->address + fixup->offset) {
                  long remaining = stmt->address + fixup->offset + (long)fixup->width - address - 1;
                  octet = (value >> (remaining * 8)) & 255;
                  if (!remaining) {
                    fixup = fixup->next;
                    if (fixup)
                      value = fixup_value(stmt, fixup, &terms);
                  }
                }
                fprintf(listing, "%02x ", octet);
                ++address;
              } else {
                fputs("   ", listing);
              }
            if (first) {
              fprintf(listing, "%c%s:%u  %s %s %s", unresolved ? 'R' : ' ', stmt->site.path, stmt->site.line,
                      stmt->fields.label, stmt->fields.op, stmt->fields.args);
              first = 0;
            }
            fputc('\n', listing);
          } while (address < stmt->end);
        }
      }
    }
  }
  if (!project.no_symbols)
    for (size_t i = 0; i < project.sources.count; ++i)
      list_symbols(listing, &project.modules[i]);
  project.listing_stream = NULL;
  int write_failed = ferror(listing);
  int close_failed = listing == stdout ? fflush(listing) : fclose(listing);
  if (write_failed || close_failed)
    fail("cannot finish listing %s", project.listing);
}

typedef enum { LIST_FULL, LIST_ERRORS, LIST_NONE } ListingMode;

static int source_suffix(const char *name) {
  size_t length = strlen(name);
  if (length < 4)
    return 0;
  const char *suffix = change_case(name + length - 4, 0);
  return same(suffix, "_asm") || same(suffix, ".asm");
}

static const char *source_path(const char *name) {
  const char *candidate = source_suffix(name) ? name : format("%s_ASM", name);
  const char *slash = last_separator(candidate);
  const char *directory = slash ? slice(candidate, slash - candidate + 1) : "";
  const char *file = slash ? slash + 1 : candidate;
  const char *found = include_in_directory(directory, file);
  return found ? found : candidate;
}

static const char *output_name(const char *source, const char *suffix) {
  size_t length = strlen(source);
  return format("%s_%s", slice(source, length - (source_suffix(source) ? 4 : 0)), suffix);
}

static const char *optional_path(int argc, char **argv, int *index, const char *previous) {
  if (*index + 1 < argc && argv[*index + 1][0] != '-')
    return argv[++*index];
  return previous;
}

static const char *required_arg(int argc, char **argv, int *index) {
  const char *arg = argv[*index];
  if (++*index == argc || !*argv[*index])
    fail("missing argument for %s", arg);
  return argv[*index];
}

/* Portable extensions opt into the previous multi-module invocation form. */
static int portable_options(int argc, char **argv) {
  if (same(argv[0], "--qmac"))
    return 1;
  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (same(arg, "--"))
      break;
    if (same(arg, "-o") || same(arg, "--sroff") || same(arg, "--section") ||
        same(arg, "--size") || starts(arg, "--size="))
      return 1;
  }
  return 0;
}

static int listing_device(const char *name) {
  const char *lower = change_case(name, 0);
  return same(lower, "ser1") || same(lower, "ser2") || same(lower, "con_") || same(name, "-");
}

static int same_output(const char *a, const char *b) {
  if (!a || !b)
    return 0;
  while (starts(a, "./"))
    a += 2;
  while (starts(b, "./"))
    b += 2;
  if (same(a, b))
    return 1;
#ifndef _WIN32
  struct stat left, right;
  return stat(a, &left) == 0 && stat(b, &right) == 0 &&
    left.st_dev == right.st_dev && left.st_ino == right.st_ino;
#else
  return same(change_case(a, 0), change_case(b, 0));
#endif
}

int qmac_main(int argc, char **argv) {
  int portable = portable_options(argc, argv);
  project.sources.items = arena_alloc(argc, sizeof(char *));
  project.includes.items = arena_alloc(argc, sizeof(char *));
  project.section_order.items = arena_alloc(argc, sizeof(char *));
  project.sroff = !portable;
  ListingMode listing_mode = portable ? LIST_NONE : LIST_FULL;
  const char *listing_override = NULL, *output_override = NULL;
  int binary = 1, operands_only = 0;
  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    if (operands_only || *arg != '-') {
      project.sources.items[project.sources.count++] = arg;
      continue;
    }
    if (same(arg, "--")) {
      operands_only = 1;
      continue;
    }
    if (same(arg, "--help") || same(arg, "-h")) {
      puts("usage: qmac source [listing [binary]] [options]\n"
           "  -NOLIST | -ERRORS [listing] | -LIST [listing]\n"
           "  -NOBIN  | -BIN [binary]\n"
           "  -NOSYM  | -SYM\n"
           "  -NOLINK\n"
           "  Host include paths: -I directory\n"
           "  Portable extensions: -o file, --sroff, --size bytes, --section name");
      free_arena(project.arena);
      return 0;
    }
    const char *option = change_case(arg, 0);
    if (same(option, "-nolist")) {
      listing_mode = LIST_NONE;
    } else if (same(option, "-list") || same(option, "--list") || same(option, "-errors")) {
      listing_mode = same(option, "-errors") ? LIST_ERRORS : LIST_FULL;
      listing_override = optional_path(argc, argv, &i, listing_override);
      if (listing_mode == LIST_ERRORS)
        project.no_symbols = 1;
    } else if (same(option, "-nosym") || same(option, "-sym")) {
      project.no_symbols = same(option, "-nosym");
    } else if (same(option, "-nobin")) {
      binary = 0;
    } else if (same(option, "-bin")) {
      binary = 1;
      output_override = optional_path(argc, argv, &i, output_override);
    } else if (same(option, "-nolink")) {
      project.sroff = 0;
    } else if (same(arg, "--sroff")) {
      project.sroff = 1;
    } else if (starts(arg, "-I")) {
      const char *include = arg[2] ? arg + 2 : required_arg(argc, argv, &i);
      project.includes.items[project.includes.count++] = include;
    } else if (same(arg, "--section")) {
      project.section_order.items[project.section_order.count++] = change_case(required_arg(argc, argv, &i), 0);
    } else if (same(arg, "-o")) {
      binary = 1;
      output_override = required_arg(argc, argv, &i);
    } else if (same(arg, "--size") || starts(arg, "--size=")) {
      const char *value = starts(arg, "--size=") ? arg + 7 : required_arg(argc, argv, &i);
      char *end;
      errno = 0;
      uintmax_t size = strtoumax(value, &end, 0);
      if (!isdigit((unsigned char)*value) || *end || errno || size > SIZE_MAX)
        fail("invalid binary size %s", value);
      project.size = (size_t)size;
      project.pad = 1;
    } else {
      fail("unknown option %s", arg);
    }
  }
  if (!project.sources.count)
    fail("a source file is required (see --help)");

  const char *positional_listing = NULL, *positional_output = NULL;
  if (!portable) {
    if (project.sources.count > 3)
      fail("expected source [listing [binary]]");
    if (project.sources.count > 1)
      positional_listing = project.sources.items[1];
    if (project.sources.count > 2)
      positional_output = project.sources.items[2];
    project.sources.items[0] = source_path(project.sources.items[0]);
    project.sources.count = 1;
  } else {
    for (size_t i = 0; i < project.sources.count; ++i) {
      const char *match = matching_input(project.sources.items[i]);
      if (match)
        project.sources.items[i] = match;
    }
  }
  project.gst_nolink = !portable && !project.sroff;
  if (project.sroff && (project.sources.count != 1 || project.pad || project.section_order.count))
    fail("SROFF output requires one source and does not accept --size or --section");

  const char *source = project.sources.items[0];
  if (binary) {
    project.output = output_override ? output_override : positional_output;
    if (!project.output)
      project.output = output_name(source, project.sroff ? "REL" : "BIN");
  }
  if (listing_mode != LIST_NONE) {
    project.listing = listing_override ? listing_override : positional_listing;
    if (!project.listing)
      project.listing = output_name(source, "LIST");
  }
  project.errors_only = listing_mode == LIST_ERRORS;
  if (same_output(project.listing, project.output))
    fail("listing and binary paths must differ");
  for (size_t i = 0; i < project.sources.count; ++i) {
    const char *input = project.sources.items[i];
    if (same_output(project.listing, input) || same_output(project.output, input))
      fail("output path matches source file %s", input);
  }
  if (project.listing) {
    project.listing_stream = listing_device(project.listing) ? stdout : fopen(project.listing, "w");
    if (!project.listing_stream)
      fail("cannot write listing %s: %s", project.listing, strerror(errno));
  }

  ArenaBlock *options = project.arena;
  project.arena = NULL;
  FILE *image = assemble();
  FILE *object = project.sroff ? write_sroff(image) : image;
  write_listing(image);
  if (object != image)
    fclose(image);
  if (binary)
    write_image(object);
  fclose(object);
  qmac_output = NULL;
  free(project.origins);
  free_arena(project.arena);
  free_arena(options);
  return 0;
}
