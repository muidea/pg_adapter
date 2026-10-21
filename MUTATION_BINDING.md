# Experimental native mutation binding

Branch: `9.00.00.00`, DuckDB: `v1.5.3`.

The default build excludes this probe. Explicitly opt in with:

```sh
cmake -S duckdb -B build/release -DPG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL=ON
cmake --build build/release --target pg_adapter_loadable_extension -j 4
```

The experimental extension registers `pg_bind_mutation_probe(VARCHAR)`, which
returns one `binding` VARCHAR containing a versioned JSON document. The input
SQL can be passed as a query parameter. The table function bind callback invokes
DuckDB Parser and Binder directly. It does not optimize, create a physical DML
plan, execute the submitted statement, or evaluate bound expressions. The query
execution callback only emits the copied document; it retains no catalog or
expression pointers after binding finishes.

Version 2 accepts single INSERT VALUES with an explicit complete column list,
single-table UPDATE and DELETE, and Boolean/SmallInt/Integer/BigInt/Varchar
target types. Version 1 was the INSERT-only prototype; consumers must explicitly
support version 2. Literals, primitive casts and dense numeric parameters are
supported. UPDATE assignments can also reference columns. Conditions accept
basic comparisons and AND/OR. The document
contains the resolved DuckDB catalog/schema/table, DuckDB entry OID, table/input
columns, expected types, physical column-index map, inferred parameter types,
and pre-optimizer logical operators, column bindings, casts and literal values.
UPDATE includes physical write-column indices and its delete/insert rewrite
flag. UPDATE/DELETE include filter expressions and GET scan-column mappings,
including virtual row identifiers. Every GET must refer to the same resolved
target entry; joins and additional sources are not exported. Virtual row IDs
are diagnostic facts, not synthesized native PostgreSQL identity predicates.
No literal is evaluated to erase a cast. Payloads may contain submitted values;
do not put documents in logs or audit records.

The probe rejects generated/default columns, visible DuckDB constraints,
functions, macros, arithmetic functions, SELECT sources, CTEs, RETURNING,
conflicts, UPDATE FROM, DELETE USING,
unsupported types, named/sparse parameters and multiple statements. It bounds
input length, row/value count, expression/plan depth, exported node count and
document length. Errors report only a fixed phase and generic rejection, not
the parser/binder cause or original SQL. Binding metadata can still involve
backend I/O; checking interruption before/after binding does not establish a
complete native cancellation deadline.

Every v2 probe result is `purpose=binding_probe`, `execution_eligible=false`. A DuckDB OID
is not a native PostgreSQL table OID/version or a production mutation Stamp.
The probe does not prove original PostgreSQL types, source defaults/constraints,
collation, source metadata freshness, external DDL serialization, complete
dependency versioning or connector equivalence. It is not a production Binder
and must not be installed in public query endpoints or used to enable writes.

The federated-query-engine integration tests exercise the actual extension:

```sh
FQE_MUTATION_BINDING_EXTENSION=/path/to/experimental/pg_adapter.duckdb_extension \
  go test -mod=vendor ./internal/initiators/duckdb/biz \
  -run '^TestNativeMutationBindingProbe$' -count=1 -v
```

For disposable native PostgreSQL READ_ONLY ATTACH validation, additionally set
`FQE_MUTATION_BINDING_POSTGRES_EXTENSION` to the v1.5.3 postgres_scanner extension
and `MUTATION_POSTGRES_TEST_DSN_FILE` to a private DSN file; run
`TestNativePostgresMutationBindingProbe`. This creates and cleans a unique schema
in the source. Absent configuration is explicitly skipped, never reported as a
successful native backend check.

The Go `internal/mutation.DecodeBindingProbe` reader pins version 2 and DuckDB
v1.5.3, rejects missing/true execution eligibility, unknown fields, repeated
JSON keys and extra documents, checks bounded plan/expression shapes, resolves
column bindings against descendant producers, and validates inferred parameter
types and target-column mappings. It preserves casts symbolically; it does not
evaluate a failing cast. `BindingProbe` is a separate type from `BoundMutation`
and has no source Stamp or production Binder implementation.

Both local and native PostgreSQL tests seed duplicate rows before binding
UPDATE/DELETE, then verify count, integer sum, boolean values and text contents
are unchanged. Empty and whole-table predicates, alias/column assignments and
typed conditions are exercised without executing the submitted mutation.

After copying an experimental artifact to a private test directory, restore
the ordinary release build with `PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL=OFF`.
`TestNativeMutationBindingReleaseGate`, configured with
`FQE_MUTATION_BINDING_RELEASE_EXTENSION`, verifies probe absence and the existing
pg_adapter compatibility function. Do not overwrite deployed extension assets
with the experimental build. iSYS remains query-only.

The Go consumer now also exposes `DecodeProbeIR` in the engine's
`internal/mutation` package. It resolves projection/VALUES/scan bindings into a
separate diagnostic `ProbeIRCandidate`, preserving casts and rejecting user
rowid references, UPDATE delete/insert rewrites and excessive expanded trees.
It does not supply PostgreSQL metadata or stamps and cannot act as a production
Binder. The authorization now follows restricted identity/integer-widening/NULL cast
structures; the SQL generator additionally requires an exact cast signature and
child rules. Other cast pairs remain rejected, with no default certification.
Native integration tests validate this mapping, including reordered INSERT
columns and aliased UPDATE column assignments. No extension contract or normal
release registration changes are required for this consumer addition.

The engine additionally offers `AssociatePostgresProbe`: it checks a supplied
native/source identity association against original PostgreSQL catalog metadata,
including physical column order and separate database/relation OIDs, then seals
a diagnostic `PostgresProbePlan` with real source types/nullability. Parse OIDs
and typed Bind values are supported as independent snapshots. It has no Execute
method and does not implement Binder. The supplied association is not a proof of
production attachment/source identity, DDL coordination or cast equivalence.
Native PG fixture tests exercise this association and Bind without executing
the submitted mutations; source DDL rejects a stale metadata stamp.

Use the matching `duckdb-postgres` branch `9.00.00.00` for native PG probe
validation. Its `PostgresTableEntry::BindUpdateConstraints` explicitly initializes
`LogicalUpdate::update_is_del_and_insert` to false for native UPDATE planning.
The previous empty callback left this field uninitialized, causing intermittent
probe mapping rejection. Do not relax Go's rewrite or identity checks. Load the
rebuilt postgres_scanner artifact from a private test directory, not a deployed
extension. Cross-type explicit parameter casts such as `CAST($1 AS SMALLINT)`
remain rejected when the probe cannot export complete native parameter facts.

The native probe now validates parameter cardinality and supported non-SQLNULL
shared specifications in a fixed `parameters` phase after Binder returns. Each
parameter occurrence must have the same return type as its shared specification;
the exporter never replaces a conflicting occurrence type with that specification.
Cast `source_type` is obtained from the same checked child type. Repeated
parameters in the same context are supported; conflicting contexts are rejected
with a generic phase-only error, without SQL, values or native error details.

Cross-type parameter casts still need a separate symbolic native typed-parameter
binding/rebinding contract. DuckDB's `BoundCastExpression::AddCastToTypeInternal`
can invalidate a shared parameter specification on a second target type and
change the occurrence type without retaining a cast node. Value-based rebind
replaces parameters with constants. Neither typed NULL, SQL AST reconstruction
nor occurrence-only inference supplies the missing native facts; this is not
merely an omitted JSON field. The probe continues to reject these inputs.

The diagnostic IR consumer normalizes n-ary AND/OR to balanced binary trees
while preserving leaf order and mixed boundaries. Extra nodes and final depth
are budgeted. Native PG tests compare generated Boolean predicates against
DuckDB over TRUE/FALSE/NULL combinations using SELECT only, without executing
the generated DELETE. Explicit operator/leaf certification is still required.

The engine's `TestNativeMutationServiceLive` additionally runs the associated
native binding through Service and actual PostgreSQL CRUD in a unique disposable
schema. Its Binder, grants, rules and audit sink exist only in the test binary.
A separately held SHARE UPDATE EXCLUSIVE lock guards the target from metadata
read/binding through execution while the write connection stays in autocommit.
This fixture ownership is not production certification or a public write route.
Run the engine's `scripts/verify-mutation-live.sh` with experimental, matching
postgres_scanner and normal OFF release artifacts plus a disposable private DSN
file. Every required native/live/release check must run and pass; skip or absent
tests fail the gate. The reply-loss fixture requires explicit `sslmode=disable`
in an isolated network; TLS needs independent validation.

The live gate now also requires `TestNativePostgresProtocolLive`: real lib/pq
and pgproto3 TCP clients exercise the reusable FedClient mutation protocol,
sealed symbolic Parse and independent typed Bind, then actual source CRUD.
Write authorization follows successful service login; no external write RBAC
API is required. A source login with SELECT only returns PostgreSQL 42501 on
DELETE, and a real CancelRequest cancels a confirmed row-lock wait. The source
fixture needs CREATEROLE and cleans the temporary role/schema/listener.
Native Binder/association/DDL ownership and expression rules are still test
fixtures; ordinary application bootstrap and iSYS remain query-only.

## Restricted PostgreSQL runtime binding (v3)

The same explicit experimental ON build also registers
`pg_bind_postgres_mutation(VARCHAR)`. It reuses the bounded native pre-optimizer
facts but requires an explicit catalog.schema.table target in a PostgreSQL
catalog. Its separate v3 contract has purpose=postgres_mutation_binding,
execution_eligible=true, qualified_target=true and catalog_type=postgres.
Eligibility only permits entry into the engine coordinator; it never authorizes
sending SQL. No physical native mutation plan is executed by this function.

The engine's DecodePostgresNativeBinding accepts only v3, while DecodeBindingProbe
continues accepting only diagnostic v2. PostgresNativeBinder requires the actual
catalog owner/source configuration, epochs, original source metadata and explicit
certification. The initial runtime profile was postgres-16.15-restricted-v1 with
DuckDB v1.5.3. Source execution uses a single fixed connection transaction and an
already-bound named PostgreSQL portal before metadata/epoch verification.

TestPostgresCRUDRuntimeLive validates this actual runtime and PG client path.
The ordinary release remains OFF; keep the ON artifact separate and explicitly
supply it only to a configured CRUD runtime. iSYS and HTTP remain query-only.
TLS is outside the current stage. See federated-query-engine/docs/CRUD代理live验证.md
for the current live gate and configuration limitations.

## Core DML runtime profile v2 (2026-10-21)

The experimental build also registers `pg_bind_postgres_mutation_v2(VARCHAR)`.
The engine's `postgres-16.15-restricted-v2` profile requires this versioned entry
point at initialization and for every bind; an old ON artifact cannot silently
substitute for it. The JSON isolation contract remains v3. The ordinary OFF
artifact registers none of the three mutation binding functions.

Coordinated PostgreSQL binding now admits visible NOT NULL and UNIQUE/primary
constraints without removing them from the actual Binder. The source owner
independently verifies immediate ordinary primary/unique constraints and valid
simple B-tree indexes with default built-in opclasses, capturing full source
catalog rows and versions. No native physical DML plan is executed. Diagnostic
v2 continues refusing visible constraints and incomplete INSERT column lists.

NOT/IS NULL/IS NOT NULL export a bounded `kind=unary` expression with one
argument; the strict reader verifies arity, Boolean output and NOT input type.
The engine normalizes the native `!=` spelling to `<>`. Source deterministic
collation facts and explicit C comparison certify Text equality/inequality only;
ordering, LIKE, nondeterministic comparisons and bound collation functions are
not authorized. Canonical t/f/true/false constant Boolean casts retain their
original string leaf and cast. Text parameters/columns and arbitrary Boolean
input spellings do not acquire a cast certification.

Coordinated INSERT permits an explicit partial column list. The physical
`column_index_map` uses UINT64_MAX for omitted columns. Explicit DEFAULT cells
are recorded by the native parser in an optional `default_cells` array of
`{row,input}` objects, with both coordinates starting at 1. These facts are
captured before Binder expands DEFAULT. The consumer requires that each site
still corresponds to a typed NULL placeholder, never an arbitrary expression.
The source adapter intentionally does not import original source defaults into
DuckDB. The owner separately verifies every source column and admits only a
single same-type PostgreSQL Const default, preserving full adbin/OID/xmin in the
source fingerprint. Only that association grants internal INSERT-default and
omission semantics; the client JSON cannot grant them. The generated source
statement preserves DEFAULT or omits the column and executes once on PostgreSQL.
No default value is evaluated in Go or DuckDB. Function/arithmetic defaults,
sequence/identity/generated columns, DEFAULT VALUES and UPDATE SET DEFAULT
remain outside this batch. Tests cover atomic source constraint failures,
default DDL invalidation, NULL/default distinction and persisted execution audit.

### Bounded membership and ranges

The same profile now exports native `IN`/`NOT IN` as `kind=membership` with
2–257 arguments (input plus 1–256 list items). Native inclusive
`BoundBetweenExpression` exports `kind=between`, `operator=BETWEEN`, and exactly
three arguments. DuckDB may already bind a parameter-free BETWEEN input to two
comparisons; those native facts are preserved. Parser checks reject functions,
subqueries and nested predicate operands in lists/ranges before Binder callbacks.
All exported operands must have the same resolved native type.

The engine lowers membership to a balanced OR of equalities, with NOT around
the complete result for NOT IN, and BETWEEN to inclusive comparisons joined by
AND. No values are evaluated, removed or rebound. Repeated inputs are limited to
scalar leaves/casts; expanded nodes and final depth are budgeted before cloning.
Existing exact cast, source type and deterministic text collation certification
still applies. The runtime admits the five certified scalar types for IN and
signed integers for BETWEEN; text ordering, arbitrary coercions, empty/oversize
lists and subqueries remain rejected. Use this revision's matched engine and ON
artifact for live validation; older ON artifacts lack the new export shapes.

### Source varchar assignment semantics

The engine also certifies PostgreSQL `pg_catalog.varchar` (OID1043), preserving
the original source typmod and collation. DuckDB binds both text and varchar as
VARCHAR, so the IR remains Text. Generated parameters are cast to TEXT, with no
local truncation; the actual PostgreSQL column applies character length and
trailing-space assignment rules. Client OID1043 is only a wire alias for an
already-bound Text parameter, not an alternative symbolic binding.

Explicit `CAST(... AS VARCHAR(n))` remains refused by the existing parsed-type
modifier check: DuckDB erases that length and exporting only VARCHAR would lose
explicit truncation semantics. This batch requires no further native changes;
the current engine reruns native rejection and ordinary OFF release checks.
Source varchar(n) constant defaults have a separately bounded engine whitelist
for PG16's built-in OID669 length coercion over exactly three Const nodes. No
default is imported into DuckDB or evaluated locally; other function defaults
and nested casts remain refused. Full source adbin/OID/xmin stay fingerprinted.

### DATE and naive microsecond TIMESTAMP

The native exporter now accepts DATE and TIMESTAMP in parsed and bound types.
It preserves typed constants, casts and symbolic parameter facts; the existing
lossless scalar-text payload also represents native calendar dates and
microsecond timestamps. The engine maps these to separate Date/Timestamp IR
types and PostgreSQL OIDs1082/1114, not Text or timezone-aware types.

The engine certifies finite Gregorian AD0001..9999 ISO input and naive timestamps
with at most six fractional digits. Relative/BC/infinite/zoned input and Text
parameter/column casts remain refused. Native source DATE/TIMESTAMP association
captures PostgreSQL OID and typmod; source TIMESTAMP(p=0..6) applies assignment
rounding once on PostgreSQL, with no local rounding. Explicit TIMESTAMP(n) casts
remain refused by the parsed-type modifier check. Other temporal native IDs,
including TIMESTAMP_TZ/S/MS/NS, are outside this batch. Decimal and TIME have
separate contracts below. Use this
revision's matching ON build and engine; ordinary OFF has no write functions.

### Exact decimal subset

The native exporter also admits built-in DECIMAL(p,s) with 1<=p<=38 and
0<=s<=p. Full type names remain in columns, parameter specifications, constants
and cast source/target facts. The engine verifies source numeric OID1700 and
typmod precision/scale against each native column, not just a generic Numeric
scalar. Unbounded/high-precision/negative-scale numeric may map to DOUBLE in the
scanner; these source types remain refused for mutation.

The engine preserves symbolic native parameter precision in ParameterSpec and
generates CAST($n AS NUMERIC(p,s)), including predicates. Only PostgreSQL applies
parameter rounding/overflow. Wire OID1700 alone cannot preserve this contract.
Text/base10000 binary input uses exact decimal strings with bounded allocation,
without floats or local rounding; exponents and NaN/Infinity are not admitted.
Native decimal casts are certified only for exact widening of both fractional
and integer capacity. Narrowing, explicit DECIMAL(p,s) casts, cross-scalar casts
and arithmetic remain refused. Use typed parameters for source rounding cases.

Constant source defaults have a separate exact engine whitelist for PG16's
built-in numeric coercion OID1703 over two Const nodes. The full source node and
versions stay fingerprinted; defaults are never evaluated in DuckDB or Go.
After precision DDL, source/native mismatch refuses new writes until the
attachment is refreshed or restarted. No native types are synthesized in Go.

### UUID and timezone-free TIME

The native exporter admits built-in UUID and TIME in parsed/bound types while
retaining symbolic parameters, constants, casts and full column type names.
The engine associates these with pg_catalog.uuid OID2950 (typmod -1) and
pg_catalog.time OID1083 (typmod -1 or precision 0..6). Domains, aliases, TIMETZ
and TIMESTAMPTZ remain refused. Explicit TIME(n) casts are still refused by
the parsed-type modifier check; source TIME(p) assignment rounding occurs only
in PostgreSQL, without local rounding or conversion through a wall-clock date.

UUID input is the standard 8-4-4-4-12 hexadecimal text (either case), or exactly
16 binary bytes. All 128 bits remain intact, including the sign-bit boundary.
TIME input is HH:MM:SS with optional 1..6 fractional digits, or signed int64
binary microseconds since midnight in [0,86400000000]. The 24:00:00 boundary
remains distinct from 00:00:00. Timezone/relative/leap-second input is refused.
Only valid literal Text leaves may cast to UUID/TIME; Text parameters/columns
and other cross-type casts remain refused. No local SQL casts are evaluated.

The engine certifies comparisons, NULL tests, bounded IN/BETWEEN and pure
same-type Const defaults. gen_random_uuid()/CURRENT_TIME and precision-wrapper
defaults are not certified. Tests compare real uuid_send/time_send output,
UUID boundary ordering, source TIME precision/DDL, binary PG protocol, rebind,
constraint rollback and recovery after invalid Bind. Use the matching ON
artifact; ordinary OFF still exports none of the mutation binding functions.

### Finite REAL and DOUBLE

The native exporter admits built-in FLOAT/DOUBLE and retains their distinct
names in columns, parameters, casts and typed constant payloads. Native scalar
text uses the engine's round-trip float formatting. The Go engine associates
only pg_catalog.float4 OID700 and pg_catalog.float8 OID701, both typmod -1;
unbounded/high-precision numeric mapped to DOUBLE by the scanner remains
refused by its original source type, not silently admitted as float8.

Client text accepts bounded decimal/exponent input, binary is exactly 4/8
network-order IEEE bytes. Finite bit patterns include signed zero and
subnormals; overflow, nonzero underflow to zero, NaN/Infinity and invalid
syntax/width are refused. Wire conversion returns float32 for REAL and float64
for DOUBLE; driver widening of float32 is exact. It never rebinds parameters
from values or evaluates SQL casts. Valid finite Text literal casts and exact
REAL-to-DOUBLE widening are certified. Text parameter/column casts,
DOUBLE-to-REAL narrowing, integer/decimal cross-casts and arithmetic are not.

Comparisons, NULL predicates, bounded IN/BETWEEN and same-type Const defaults
are supported. PostgreSQL float4send/float8send independently verify source
bits, including negative zero and minimum subnormals. Existing source
NaN/Infinity rows can still participate in certified column identity and
comparison operations, which execute entirely in PostgreSQL; finite client
input restrictions do not assert that source rows cannot contain special
values. Function defaults such as random() remain refused. Use the matching
experimental ON module; ordinary OFF exports no mutation binding functions.


### Consumer compatibility profile (2026-10-21)

The current fedQuery consumer uses `postgres-restricted-v2` with capability
`duckdb-v1.5.3:pg-16-17:guarded-crud-v2`. Stable PostgreSQL 16.x and 17.x are
admitted; full 46-case race live gates passed on 16.15 and 17.5. The previous
`postgres-16.15-restricted-v2` name remains a configuration alias. Actual server
version is still sealed and rechecked before execution, along with source
identity, original types, fingerprints and native proof. This does not admit
other PostgreSQL-compatible products or change the DuckDB v1.5.3 extension ABI.
The matching experimental ON module was installed for private application live
validation on 236.58; ordinary OFF/iSYS artifacts remain query-only. Release
`depends` artifacts were not overwritten. See the engine CRUD live record for
artifact hashes, application startup ordering and remaining resource acceptance.
