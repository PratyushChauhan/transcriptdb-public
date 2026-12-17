import { Database } from 'bun:sqlite'
import { mkdirSync } from 'node:fs'
import { homedir } from 'node:os'
import { dirname, join } from 'node:path'
import { log } from './log'

export const DEFAULT_DB = process.env.TRANSCRIPTDB_DB ?? join(homedir(), '.local/share/transcriptdb/transcripts.db')

// Append-only list: never edit a shipped migration, add a new one.
const MIGRATIONS = [
  `
  create table machines (id integer primary key, hostname text not null unique, os text not null);
  create table source_files (
    id integer primary key, machine_id integer not null references machines, adapter text not null,
    kind text not null, path text not null, cursor text, last_seen_at integer, unique (machine_id, path));

  -- Raw archive: redacted source records packed into zstd chunks. Normalization never rewrites it.
  create table chunks (id integer primary key, data blob not null, raw_size integer not null, n integer not null);
  create table records (
    id integer primary key, source_file_id integer not null references source_files, key text not null,
    seq integer not null, sha256 blob not null, chunk_id integer not null references chunks, off integer not null,
    len integer not null, observed_at integer not null, redaction_version integer not null,
    unique (source_file_id, key, sha256));
  create index records_by_file on records (source_file_id, seq, id);
  create table redactions (record_id integer not null references records, rule text not null, tag text not null);

  -- Normalized layer: derived from records, replaced per source file on every (re)build.
  create table sessions (
    id integer primary key, source_file_id integer not null references source_files, agent text not null,
    external_id text not null, parent_external_id text, cwd text, git_branch text, title text, model text,
    agent_version text, started_at integer, ended_at integer, meta text);
  create index sessions_by_file on sessions (source_file_id);
  create index sessions_by_ext on sessions (agent, external_id);
  create table messages (
    id integer primary key, session_id integer not null references sessions on delete cascade, seq integer not null,
    external_id text, parent_external_id text, role text not null, model text, created_at integer, usage text,
    meta text, record_id integer);
  create index messages_by_session on messages (session_id, seq);
  create table parts (
    id integer primary key, message_id integer not null references messages on delete cascade, idx integer not null,
    kind text not null, tool_name text, tool_call_id text, text text, data text, opaque integer not null default 0);
  create index parts_by_message on parts (message_id);
  create virtual table parts_fts using fts5 (text, content = 'parts', content_rowid = 'id');
  create trigger parts_ai after insert on parts begin insert into parts_fts (rowid, text) values (new.id, new.text); end;
  create trigger parts_ad after delete on parts begin
    insert into parts_fts (parts_fts, rowid, text) values ('delete', old.id, old.text); end;
  `,
  // v2: track how far each source is normalized, so remote batches can normalize once after the final batch.
  `
  alter table source_files add column normalized_upto integer not null default 0;
  update source_files set normalized_upto = coalesce((select max(id) from records r where r.source_file_id = source_files.id), 0);
  `,
  // v3: last_seen_at means "new records last stored" (local passes used to stamp every source on every pass).
  `
  update source_files set last_seen_at = (select max(observed_at) from records r where r.source_file_id = source_files.id);
  `,
]

/**
 * Opens (creating if needed) the transcriptdb database and applies pending migrations.
 *
 * Args:
 *   path: SQLite file path. Defaults to $TRANSCRIPTDB_DB or ~/.local/share/transcriptdb/transcripts.db.
 *
 * Returns:
 *   An open Database in WAL mode with foreign keys enforced.
 */
export function openDb(path = DEFAULT_DB): Database {
  if (path !== ':memory:') mkdirSync(dirname(path), { recursive: true })
  const db = new Database(path, { create: true, strict: true })
  db.exec('pragma journal_mode = wal; pragma synchronous = normal; pragma foreign_keys = on; pragma busy_timeout = 10000')
  const { user_version } = db.query('pragma user_version').get() as { user_version: number }
  MIGRATIONS.slice(user_version).forEach((sql, i) => {
    db.transaction(() => {
      db.exec(sql)
      db.exec(`pragma user_version = ${user_version + i + 1}`)
    })()
    log.info('db', 'applied migration', { version: user_version + i + 1, path })
  })
  return db
}
