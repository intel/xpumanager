#!/usr/bin/env python3
#
# Copyright (C) 2026 Intel Corporation
#
# SPDX-License-Identifier: MIT
"""Generate cyaml schemas from C headers.

The generator works in three stages:

1. parse:   C headers -> Headers (struct, enum and typedef declarations)
2. build:   Headers -> Model (the YAML document: mappings of typed fields)
3. emit:    Model -> cyaml schemas

Annotations in struct member comments (// gen: <directive>[, <directive>...]):
  flatten    - inline a struct member's own members into the containing mapping
  count=NAME - on a fixed array: integer member NAME holds the element count
  ignore     - leave the member out of the document
  key=NAME   - use NAME as the YAML key instead of the CamelCase member name

On an enumerator, key=NAME sets its YAML string instead of the enumerator name.
"// gen: enum" after a typedef enum writes sequences of the enum as its
enumerator names. Elsewhere the enum is a number.

Usage:
    python3 hack/generate-cyaml.py [options]
"""

from __future__ import annotations

import argparse
import itertools
import logging
import re
import sys
from collections.abc import Iterable, Sequence
from collections.abc import Mapping as MappingABC
from dataclasses import dataclass, field
from enum import StrEnum, auto
from functools import cached_property
from pathlib import Path

log = logging.getLogger(Path(__file__).stem)

GENERATOR = f"hack/{Path(__file__).name}"


class GenError(Exception):
    """Invalid input: the headers, the annotations or the options."""


# ---------------------------------------------------------------------------
# Stage 1: parse
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Annotations:
    """The // gen: directives of one struct member or enumerator."""

    ignore: bool = False
    flatten: bool = False
    count: str = ""
    key: str = ""

    @classmethod
    def parse(cls, line: str) -> Annotations:
        """Parse the // gen: comment of a source line, if any."""
        m = re.search(r"//\s*gen:\s*(.+)", line)
        if not m:
            return cls()
        values: dict[str, bool | str] = {}
        for directive in (d.strip() for d in m.group(1).split(",")):
            name, eq, value = directive.partition("=")
            if name in values:
                raise GenError(f"repeated gen annotation {name!r} in line: {line.strip()}")
            if name in ("ignore", "flatten") and not eq:
                values[name] = True
            elif name in ("count", "key") and re.fullmatch(r"[\w.]+", value):
                values[name] = value
            else:
                raise GenError(f"unknown gen annotation {directive!r} in line: {line.strip()}")
        return cls(**values)

    def check(self, context: str) -> None:
        """Reject annotations that cannot be combined."""
        for name in ("ignore", "flatten"):
            if getattr(self, name) and self != Annotations(**{name: True}):
                raise GenError(f"{context}: '{name}' cannot be combined with other annotations")


# Annotations for upstream headers we cannot modify.
MEMBER_ANNOTATION_OVERRIDES: dict[tuple[str, str], Annotations] = {
    ("zes_fan_speed_table_t", "table"): Annotations(count="numPoints"),
    # Handled through sysman_uuid_t wrapper members.
    ("ze_device_properties_t", "uuid"): Annotations(ignore=True),
    ("zes_device_ext_properties_t", "uuid"): Annotations(ignore=True),
    ("zes_intel_info_log_metadata_exp", "uuid"): Annotations(ignore=True),
    ("zes_driver_properties_t", "uuid"): Annotations(ignore=True),
    ("zes_info_log_metadata_ext_t", "uuid"): Annotations(ignore=True),
    # Computed by the stub from the configured record data.
    ("zes_intel_info_log_metadata_exp", "lengthOfData"): Annotations(ignore=True),
    ("zes_intel_info_log_metadata_exp", "offset"): Annotations(ignore=True),
    ("zes_info_log_metadata_ext_t", "lengthOfData"): Annotations(ignore=True),
    ("zes_info_log_metadata_ext_t", "offset"): Annotations(ignore=True),
    # Derived from the OemSerialId and VendorName strings.
    ("zes_oem_serial_id_ext_properties_t", "length"): Annotations(ignore=True),
    ("zes_memory_vendor_info_ext_properties_t", "length"): Annotations(ignore=True),
    # Replaced by sysman_device_core_properties_t, which adds a Uuid string. A
    # second "Core" key would shadow it once zes_device_properties_t is flattened.
    ("zes_device_properties_t", "core"): Annotations(ignore=True),
}


@dataclass(frozen=True)
class Member:
    """One struct member declaration."""

    type: str
    name: str
    is_ptr: bool
    array_size: str  # "" if not a fixed array
    annotations: Annotations


@dataclass(frozen=True)
class StructDecl:
    """One typedef struct."""

    name: str
    file: str  # base name of the declaring header
    members: tuple[Member, ...]
    unparsed: tuple[str, ...]  # member declarations not understood


# Member declaration: [const] type [*] name [[size]]
_MEMBER_RE = re.compile(
    r"""^(?:const\s+)?
        (?P<type>\w[\w\s]*?)
        (?:\s+|\s*(?P<ptr>\*)\s*)
        (?P<name>\w+)
        (?:\[(?P<size>\w+)\])?
        \s*;$""",
    re.VERBOSE,
)

_STRUCT_START_RE = re.compile(r"typedef\s+struct(?:\s+_?\w+)?\s*\{")
_ENUM_RE = re.compile(r"typedef\s+enum\b[^{]*\{([^}]*)\}\s+(\w+)\s*;([^\n]*)")
_ALIAS_RE = re.compile(r"^typedef\s+(\w+)\s+(\w+)\s*;", re.MULTILINE)
_STRUCT_NAME_RE = re.compile(r"\s*(\w+)\s*;")


def _struct_bodies(text: str) -> Iterable[tuple[str, str]]:
    """Yield (name, body) for each typedef struct, nested braces included."""
    for m in _STRUCT_START_RE.finditer(text):
        depth, i = 1, m.end()
        while i < len(text) and depth:
            depth += {"{": 1, "}": -1}.get(text[i], 0)
            i += 1
        if name := _STRUCT_NAME_RE.match(text, i):
            yield name.group(1), text[m.end() : i - 1]


def _is_comment(line: str) -> bool:
    """Whether a stripped source line is a comment line."""
    return line.startswith(("//", "/*", "*"))


def _parse_members(struct: str, body: str) -> tuple[list[Member], list[str]]:
    members, unparsed = [], []
    for line in (raw.strip() for raw in body.splitlines()):
        code = re.split(r"\s*//", line)[0].strip()
        if _is_comment(line) or not code.endswith(";"):
            continue
        if re.search(r":\s*\d+\s*;$", code):
            continue  # a bitfield
        m = _MEMBER_RE.match(code)
        if not m:
            unparsed.append(code)
            continue
        annotations = Annotations.parse(line)
        override = MEMBER_ANNOTATION_OVERRIDES.get((struct, m["name"]))
        if override is not None:
            if annotations != Annotations():
                raise GenError(f"{struct}.{m['name']}: both a // gen: annotation and an override")
            annotations = override
        annotations.check(f"{struct}.{m['name']}")
        members.append(Member(m["type"], m["name"], bool(m["ptr"]), m["size"] or "", annotations))
    return members, unparsed


def _parse_enum_table(name: str, body: str) -> list[tuple[str, str]]:
    """Return (YAML string, enumerator) per enumerator of a // gen: enum."""
    table = []
    for line in (raw.strip() for raw in body.splitlines()):
        if not line or _is_comment(line):
            continue
        m = re.match(r"\w+", line)
        if not m:
            raise GenError(f"{name}: cannot parse enumerator: {line}")
        ann = Annotations.parse(line)
        if ann != Annotations(key=ann.key):
            raise GenError(f"{name}.{m.group(0)}: only 'key' is allowed on an enumerator")
        table.append((ann.key or m.group(0), m.group(0)))
    strings = [string for string, _ in table]
    dups = sorted({s for s in strings if strings.count(s) > 1})
    if dups:
        raise GenError(f"{name}: duplicate enumerator string(s): {', '.join(dups)}")
    return table


class Kind(StrEnum):
    """What a C type is in the YAML document."""

    BOOL = auto()
    INT = auto()
    UINT = auto()
    FLOAT = auto()
    ENUM = auto()  # a number
    CHAR = auto()  # a string if a char array
    MAPPING = auto()  # a struct
    ENUM_NAME = auto()  # a // gen: enum, written as the enumerator name


SCALAR_KINDS = frozenset({Kind.BOOL, Kind.INT, Kind.UINT, Kind.FLOAT, Kind.ENUM})

PRIMITIVES: dict[str, Kind] = {
    "char": Kind.CHAR,
    "ze_bool_t": Kind.BOOL,
    "float": Kind.FLOAT,
    "double": Kind.FLOAT,
    **dict.fromkeys(("int8_t", "int16_t", "int32_t", "int64_t"), Kind.INT),
    **dict.fromkeys(
        ("uint8_t", "uint16_t", "uint32_t", "uint64_t", "size_t", "uintptr_t"),
        Kind.UINT,
    ),
}


@dataclass
class Headers:
    """Declarations parsed from a set of C headers. Later headers win."""

    structs: dict[str, StructDecl] = field(default_factory=dict)
    enums: set[str] = field(default_factory=set)
    enum_tables: dict[str, list[tuple[str, str]]] = field(default_factory=dict)
    aliases: dict[str, str] = field(default_factory=dict)

    @classmethod
    def from_files(cls, paths: Iterable[str | Path]) -> Headers:
        """Parse header files, in order."""
        return cls.from_texts(
            (Path(p).name, Path(p).read_text(encoding="utf-8")) for p in paths
        )

    @classmethod
    def from_texts(cls, texts: Iterable[tuple[str, str]]) -> Headers:
        """Parse (file name, header text) pairs, in order."""
        h = cls()
        for file, text in texts:
            for name, body in _struct_bodies(text):
                members, unparsed = _parse_members(name, body)
                h.structs[name] = StructDecl(
                    name, file, tuple(members), tuple(unparsed)
                )
            for m in _ENUM_RE.finditer(text):
                h.enums.add(m.group(2))
                gen = re.search(r"//\s*gen:(.*)", m.group(3))
                if gen and gen.group(1).strip() != "enum":
                    raise GenError(f"{m.group(2)}: only 'enum' is allowed on an enum")
                if gen:
                    h.enum_tables[m.group(2)] = _parse_enum_table(m.group(2), m.group(1))
                elif re.search(r"//\s*gen:", m.group(1)):
                    raise GenError(f"{m.group(2)}: enumerator annotations require // gen: enum")
            for base, alias in _ALIAS_RE.findall(text):
                if alias != base:
                    h.aliases[alias] = base

        for struct, member in sorted(MEMBER_ANNOTATION_OVERRIDES):
            if struct not in h.structs:
                raise GenError(f"MEMBER_ANNOTATION_OVERRIDES: no such struct: {struct}")
            if all(m.name != member for m in h.structs[struct].members):
                raise GenError(f"MEMBER_ANNOTATION_OVERRIDES: {struct} has no member {member}")
        return h

    def resolve(self, name: str, context: str) -> tuple[Kind, str]:
        """Return the kind of a type and its name with typedef aliases resolved."""
        seen: list[str] = []
        current = name
        while True:
            if current in PRIMITIVES:
                return PRIMITIVES[current], current
            if current in self.enums:
                return Kind.ENUM, current
            if current in self.structs:
                return Kind.MAPPING, current
            if current not in self.aliases:
                via = f" (via {current})" if current != name else ""
                raise GenError(f"{context}: unrecognized type {name}{via}")
            if current in seen:
                raise GenError(f"{context}: typedef cycle while resolving type {name}")
            seen.append(current)
            current = self.aliases[current]


# ---------------------------------------------------------------------------
# Stage 2: build
# ---------------------------------------------------------------------------

# Level Zero structure chaining, never in the document.
SKIP_MEMBERS = frozenset({"stype", "pNext"})

# Element types that a scalar sequence can have, with their cyaml value macro.
SCALAR_ELEM_TYPES = {"double": "CYAML_VALUE_FLOAT", "uint64_t": "CYAML_VALUE_UINT"}


class Storage(StrEnum):
    """How the C struct stores a field's value(s)."""

    INLINE = auto()  # one value, a string for a char array
    POINTER = auto()  # one value or NULL
    SEQ_FIXED = auto()  # a fixed-size array, all of it in the document
    SEQ_BOUNDED = auto()  # a fixed-size array, the used length in a count member
    SEQ_DYNAMIC = auto()  # a pointer, the length in a count member


SEQ_STORAGES = frozenset({Storage.SEQ_FIXED, Storage.SEQ_BOUNDED, Storage.SEQ_DYNAMIC})


@dataclass(frozen=True)
class Field:
    """One YAML key of a mapping and the C member behind it."""

    key: str
    path: str  # C member path from the mapping's struct, dotted if flattened
    kind: Kind
    type: str  # resolved C type: a struct, an enum or a primitive
    storage: Storage
    size: str = ""  # array size, for a char array and SEQ_FIXED/SEQ_BOUNDED
    count: str = ""  # count member path, for SEQ_BOUNDED/SEQ_DYNAMIC


@dataclass(frozen=True)
class MappingType:
    """A YAML mapping: one C struct."""

    name: str
    fields: tuple[Field, ...]


@dataclass(frozen=True)
class Model:
    """The document the generated code reads and writes."""

    root: str
    state: list[MappingType]
    enum_tables: dict[str, list[tuple[str, str]]]  # of ENUM_NAME fields


def to_yaml_key(name: str) -> str:
    """C member name -> YAML key: CamelCase."""
    if "_" in name or name.islower():
        return "".join(w.capitalize() for w in name.split("_"))
    return name[0].upper() + name[1:]


def is_return_values(struct: str) -> bool:
    """Whether struct holds the ReturnValues of one hierarchy level."""
    return struct.endswith("_rv_t")


def count_pairs(members: Sequence[Member]) -> dict[str, str]:
    """Return {pointer member: count member} for each x_count member followed by pointer x."""
    return {
        cur.name: prev.name
        for prev, cur in itertools.pairwise(members)
        if cur.is_ptr and not cur.array_size and not prev.is_ptr and prev.name == f"{cur.name}_count"
    }


@dataclass(frozen=True)
class _Scope:
    """A struct whose members become fields of the mapping for container."""

    container: str
    decl: StructDecl
    prefix: str = ""  # member path of the flattened struct, with a trailing "."
    flatten_chain: tuple[str, ...] = ()  # struct types being flattened, container first

    @cached_property
    def pairs(self) -> dict[str, str]:
        """{pointer member: count member} of decl."""
        return count_pairs(self.decl.members)

    def where(self, m: Member) -> str:
        """Member m's path from container, for diagnostics."""
        return f"{self.container}.{self.prefix}{m.name}"


class ModelBuilder:
    """Builds a mapping per struct, each struct once."""

    def __init__(self, headers: Headers) -> None:
        self.headers = headers
        self.mappings: dict[str, MappingType] = {}
        self.enum_tables: dict[str, list[tuple[str, str]]] = {}

    def collect(self, root: str) -> list[MappingType]:
        """Build root and the structs it needs, dependencies first."""
        if root not in self.headers.structs:
            raise GenError(f"none of the parsed headers defines the root struct {root}")
        order: list[MappingType] = []
        stack: list[str] = []

        def visit(name: str) -> None:
            if name in self.mappings:
                return
            if name in stack:
                raise GenError(f"struct dependency cycle: {' -> '.join([*stack, name])}")
            stack.append(name)
            mapping = self._build_mapping(self.headers.structs[name])
            for f in mapping.fields:
                if f.kind is Kind.MAPPING:
                    visit(f.type)
            stack.pop()
            self.mappings[name] = mapping
            order.append(mapping)

        visit(root)
        return order

    def _build_mapping(self, decl: StructDecl) -> MappingType:
        if is_return_values(decl.name):
            return self._build_return_values(decl)
        fields = self._build_fields(_Scope(decl.name, decl, flatten_chain=(decl.name,)))
        keys: dict[str, str] = {}
        for f in fields:
            clash = keys.setdefault(f.key, f.path)
            if clash != f.path:
                raise GenError(f"{decl.name}: duplicate YAML key {f.key} for members {clash} and {f.path}")
        return MappingType(decl.name, tuple(fields))

    def _build_return_values(self, decl: StructDecl) -> MappingType:
        """The ze_result_t per function, keyed by the function name."""
        _check_parsed(decl)
        fields = []
        for m in decl.members:
            if m.annotations != Annotations():
                raise GenError(f"{decl.name}.{m.name}: annotations are unsupported on return values")
            kind, ctype = self.headers.resolve(m.type, f"{decl.name}.{m.name}")
            if kind not in SCALAR_KINDS or m.is_ptr or m.array_size:
                raise GenError(f"{decl.name}.{m.name}: a return value must be a scalar")
            fields.append(Field(m.name, m.name, kind, ctype, Storage.INLINE))
        return MappingType(decl.name, tuple(fields))

    def _build_fields(self, scope: _Scope) -> list[Field]:
        _check_parsed(scope.decl)
        fields: list[Field] = []
        for m in scope.decl.members:
            if m.name in SKIP_MEMBERS or m.name in scope.pairs.values() or m.annotations.ignore:
                continue
            kind, ctype = self.headers.resolve(m.type, scope.where(m))
            if m.annotations.flatten:
                fields += self._build_flattened(scope, m, kind, ctype)
            else:
                fields.append(self._build_field(scope, m, kind, ctype))
        return fields

    def _build_flattened(self, scope: _Scope, m: Member, kind: Kind, ctype: str) -> list[Field]:
        context = scope.where(m)
        if kind is not Kind.MAPPING or m.is_ptr or m.array_size or is_return_values(ctype):
            raise GenError(f"{context}: 'flatten' can only be specified on struct members")
        if ctype in scope.flatten_chain:
            raise GenError(f"{context}: flatten recursion cycle on type {ctype}")
        inner = self.headers.structs[ctype]
        prefix = f"{scope.prefix}{m.name}."
        return self._build_fields(_Scope(scope.container, inner, prefix, (*scope.flatten_chain, ctype)))

    def _check_count_member(self, scope: _Scope, m: Member) -> None:
        context, name = scope.where(m), m.annotations.count
        if name == m.name:
            raise GenError(f"{context}: an array cannot be its own count member")
        c = next((other for other in scope.decl.members if other.name == name), None)
        if c is None:
            raise GenError(f"{context}: count member {name} not found")
        kind, _ = self.headers.resolve(c.type, scope.where(c))
        if kind not in (Kind.INT, Kind.UINT) or c.is_ptr or c.array_size:
            raise GenError(f"{context}: count member {name} must be an integer")
        if any(o is not m and o.annotations.count == name for o in scope.decl.members):
            raise GenError(f"{context}: unsupported: count member {name} shared by several arrays")

    def _build_field(self, scope: _Scope, m: Member, kind: Kind, ctype: str) -> Field:
        context, ann = scope.where(m), m.annotations
        size = count = ""
        if m.array_size and m.is_ptr:
            raise GenError(f"{context}: arrays of pointers are not supported")
        if m.array_size:
            size = m.array_size
            if kind is Kind.CHAR:
                if ann.count:
                    raise GenError(f"{context}: 'count' cannot be specified on a char array")
                storage = Storage.INLINE
            elif ann.count:
                self._check_count_member(scope, m)
                storage, count = Storage.SEQ_BOUNDED, scope.prefix + ann.count
            else:
                storage = Storage.SEQ_FIXED
        elif ann.count:
            raise GenError(f"{context}: 'count' can only be specified on fixed arrays")
        elif m.name in scope.pairs:
            storage, count = Storage.SEQ_DYNAMIC, scope.prefix + scope.pairs[m.name]
        else:
            storage = Storage.POINTER if m.is_ptr else Storage.INLINE
        if kind is Kind.ENUM and ctype in self.headers.enum_tables and storage in SEQ_STORAGES:
            kind = Kind.ENUM_NAME  # elsewhere a number
            self.enum_tables[ctype] = self.headers.enum_tables[ctype]

        f = Field(
            ann.key or to_yaml_key(m.name),
            scope.prefix + m.name,
            kind,
            ctype,
            storage,
            size,
            count,
        )
        _check_field(f, context)
        return f


def _check_parsed(decl: StructDecl) -> None:
    if decl.unparsed:
        decls = "; ".join(decl.unparsed)
        raise GenError(f"{decl.name}: cannot parse member declaration(s): {decls}")


def _check_field(f: Field, context: str) -> None:
    if f.kind is Kind.CHAR and f.storage is Storage.INLINE and not f.size:
        raise GenError(f"{context}: a single char is not supported")
    has_elem_schema = f.kind in (Kind.MAPPING, Kind.ENUM_NAME) or f.type in SCALAR_ELEM_TYPES
    if f.storage in SEQ_STORAGES and not has_elem_schema:
        raise GenError(f"{context}: no schema for element type {f.type}")


def build_model(headers: Headers, root: str) -> Model:
    """Build the state document from root."""
    builder = ModelBuilder(headers)
    state = builder.collect(root)
    return Model(root, state, builder.enum_tables)


# ---------------------------------------------------------------------------
# Stage 3: emit
# ---------------------------------------------------------------------------


def var_name(ctype: str, suffix: str) -> str:
    """C variable name for a type: zes_freq_range_t, "_fields" -> zes_freq_range_fields."""
    return re.sub(r"_t$", "", ctype) + suffix


def fields_var(ctype: str) -> str:
    """Name of a mapping's cyaml_schema_field_t array."""
    return var_name(ctype, "_fields")


def schema_var(ctype: str) -> str:
    """Name of a type's cyaml_schema_value_t."""
    return var_name(ctype, "_schema")


def include_guard(file_name: str) -> str:
    """Include guard macro for a generated header."""
    return re.sub(r"\W", "_", file_name).upper()


@dataclass(frozen=True)
class GenFiles:
    """Names of the generated files, for #includes and include guards."""

    state_header: str  # declares the root struct
    state_schemas: str


NULLABLE = "SYSMAN_NULLABLE_PTR_FLAGS"

# A NULL pointer saves as an absent key. An empty or null value loads as NULL.
NULLABLE_DEFINE = f"#define {NULLABLE} (CYAML_FLAG_OPTIONAL | CYAML_FLAG_POINTER_NULL_STR)"

_CYAML_SCALAR = {
    Kind.BOOL: "BOOL",
    Kind.INT: "INT",
    Kind.UINT: "UINT",
    Kind.FLOAT: "FLOAT",
    Kind.ENUM: "UINT",
}


def cyaml_field(f: Field, container: str) -> str:  # pylint: disable=too-many-return-statements
    """The cyaml_schema_field_t initializer for one field."""
    key, target = f'"{f.key}"', f"{container}, {f.path}"
    elem = f"&{schema_var(f.type)}"
    match f.storage, f.kind:
        case Storage.INLINE, Kind.CHAR:
            return f"CYAML_FIELD_STRING({key}, CYAML_FLAG_OPTIONAL, {target}, 0)"
        case Storage.INLINE, Kind.MAPPING:
            return f"CYAML_FIELD_MAPPING({key}, CYAML_FLAG_OPTIONAL, {target}, {fields_var(f.type)})"
        case Storage.INLINE, _:
            return f"CYAML_FIELD_{_CYAML_SCALAR[f.kind]}({key}, CYAML_FLAG_OPTIONAL, {target})"
        case Storage.POINTER, Kind.CHAR:
            return f"CYAML_FIELD_STRING_PTR({key}, {NULLABLE}, {target}, 0, CYAML_UNLIMITED)"
        case Storage.POINTER, Kind.MAPPING:
            return f"CYAML_FIELD_MAPPING_PTR({key}, {NULLABLE}, {target}, {fields_var(f.type)})"
        case Storage.POINTER, _:
            return f"CYAML_FIELD_{_CYAML_SCALAR[f.kind]}_PTR({key}, {NULLABLE}, {target})"
        case Storage.SEQ_FIXED, _:
            return f"CYAML_FIELD_SEQUENCE_FIXED({key}, CYAML_FLAG_OPTIONAL, {target}, {elem}, {f.size})"
        case Storage.SEQ_BOUNDED, _:
            return f"CYAML_FIELD_SEQUENCE_COUNT({key}, CYAML_FLAG_OPTIONAL, {target}, {f.count}, {elem}, 0, {f.size})"
        case Storage.SEQ_DYNAMIC, _:
            return f"CYAML_FIELD_SEQUENCE_COUNT({key}, {NULLABLE}, {target}, {f.count}, {elem}, 0, CYAML_UNLIMITED)"
    raise AssertionError(f"unhandled field {f}")


def render_schemas(
    mappings: Sequence[MappingType],
    roots: Iterable[str],
    enum_tables: MappingABC[str, list[tuple[str, str]]],
    provided: frozenset[str] = frozenset(),
) -> tuple[list[str], frozenset[str]]:
    """Return the schema definitions for mappings and the value schemas defined.

    A value schema is defined for a sequence element or a root, unless provided
    by an earlier file. A root's value schema is a pointer one, so that cyaml
    allocates the document on load.
    """
    roots = frozenset(roots)
    refs = set(roots)
    for m in mappings:
        for f in m.fields:
            if f.storage in SEQ_STORAGES:
                refs.add(f.type)
    refs -= provided

    defined_here = {m.name for m in mappings}
    undefined = refs - defined_here - enum_tables.keys() - SCALAR_ELEM_TYPES.keys()
    if undefined:
        missing = sorted(schema_var(r) for r in undefined)
        raise GenError(f"value schemas that nothing defines: {missing}")

    out = []
    for ctype, macro in SCALAR_ELEM_TYPES.items():
        if ctype in refs:
            value = f"{macro}(CYAML_FLAG_DEFAULT, {ctype})"
            out.append(f"static const cyaml_schema_value_t {schema_var(ctype)} = {{{value}}};")
    for enum in sorted(refs & enum_tables.keys()):
        strvals = var_name(enum, "_strvals")
        out.append(f"static const cyaml_strval_t {strvals}[] = {{")
        out += [f'\t{{"{string}", {enumerator}}},' for string, enumerator in enum_tables[enum]]
        out.append("};")
        out.append(
            f"static const cyaml_schema_value_t {schema_var(enum)} = {{CYAML_VALUE_ENUM(CYAML_FLAG_DEFAULT, {enum},"
            f" {strvals}, CYAML_ARRAY_LEN({strvals}))}};"
        )
    out.append("")
    for m in mappings:
        out.append(f"static const cyaml_schema_field_t {fields_var(m.name)}[] = {{")
        out += [f"\t{cyaml_field(f, m.name)}," for f in m.fields]
        out.append("\tCYAML_FIELD_END};")
        if m.name in refs:
            flag = "CYAML_FLAG_POINTER" if m.name in roots else "CYAML_FLAG_DEFAULT"
            out.append(
                f"static const cyaml_schema_value_t {schema_var(m.name)} = "
                f"{{CYAML_VALUE_MAPPING({flag}, {m.name}, {fields_var(m.name)})}};"
            )
        out.append("")
    return out, frozenset(refs)


def _c_banner() -> str:
    return "\n".join(
        [
            "/*",
            " * Copyright (C) 2026 Intel Corporation",
            " * SPDX-License-Identifier: MIT",
            " *",
            f" * Code generated by {GENERATOR}. DO NOT EDIT.",
            " */",
        ]
    )


def _join(*blocks: str | Iterable[str]) -> str:
    """Join blocks of text, or of lines, into a file."""
    lines = []
    for b in blocks:
        if isinstance(b, str):
            lines.append(b)
        else:
            lines.append("\n".join(b))
    return "\n".join(lines).rstrip("\n") + "\n"


def render_state_schemas(model: Model, files: GenFiles) -> tuple[str, frozenset[str]]:
    """Return the state schema header and the value schemas it defines."""
    schemas, defined = render_schemas(model.state, [model.root], model.enum_tables)
    guard = include_guard(files.state_schemas)
    text = _join(
        _c_banner(),
        "",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        f'#include "{files.state_header}"',
        "",
        "#include <cyaml/cyaml.h>",
        "",
        NULLABLE_DEFINE,
        "",
        schemas,
        f"#undef {NULLABLE}",
        "",
        f"#endif /* {guard} */",
    )
    return text, defined


# ---------------------------------------------------------------------------
# Command line
# ---------------------------------------------------------------------------


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    """Parse the command line."""
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--header-file",
        action="append",
        dest="header_files",
        required=True,
        metavar="FILE",
        help="header file to parse (repeatable; later files override earlier)",
    )
    parser.add_argument(
        "--root-struct",
        required=True,
        metavar="TYPE",
        help="root struct type of the state",
    )
    parser.add_argument(
        "--output-file",
        metavar="FILE",
        help="output file for the state schemas (default: stdout)",
    )
    return parser.parse_args(argv)


def _write(path: str, text: str) -> None:
    Path(path).write_text(text, encoding="utf-8")
    log.info("Written: %s", path)


def run(args: argparse.Namespace) -> None:
    """Generate the files args ask for."""
    headers = Headers.from_files(args.header_files)
    model = build_model(headers, args.root_struct)
    # Without an output file, assume the conventional name.
    files = GenFiles(
        state_header=headers.structs[args.root_struct].file,
        state_schemas=Path(args.output_file).name
        if args.output_file
        else var_name(args.root_struct, "_cyaml.h"),
    )
    n_rv = sum(is_return_values(m.name) for m in model.state)
    log.info(
        "State: %d mappings (%d return values), %d enums",
        len(model.state),
        n_rv,
        len(model.enum_tables),
    )

    text, _ = render_state_schemas(model, files)
    if args.output_file:
        _write(args.output_file, text)
    else:
        sys.stdout.write(text)


def main(argv: Sequence[str] | None = None) -> int:
    """Command line entry point, returns the exit status."""
    logging.basicConfig(format="%(message)s", level=logging.INFO)
    try:
        run(parse_args(argv))
    except GenError as e:
        log.error("ERROR: %s", e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
