import assert from 'node:assert/strict';
import { createHash, randomUUID } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { DatabaseSync } from 'node:sqlite';
import test from 'node:test';
import worker from '../src/index.ts';

const migration = (name) => readFileSync(new URL(`../migrations/${name}.sql`, import.meta.url), 'utf8');
const ownerMigration = migration('0004_playlist_owner');
const playlist = {
	title: 'Community tracks',
	description: 'Original',
	authorHandle: 'listener',
	items: [{ title: 'Track', sourceUri: 'https://example.org/track' }]
};
const owner = { sub: 'account-001', email: 'listener@one.invalid', iss: 'nexartis', aud: 'nexartis' };
const other = { ...owner, sub: 'account-002', email: 'listener@two.invalid' };
const auth = (payload) => ({ valid: true, payload });

// Use the actual migrations, numbered SQL bindings, FTS and atomic batches.
function database(t) {
	const db = new DatabaseSync(':memory:');
	t.after(() => db.close());
	db.exec(migration('0001_init'));
	db.exec(migration('0002_metadata_ratings_comments_auth'));
	return db;
}

function bindDatabase(db, beforeBatch) {
	return {
		prepare(sql) {
			const statement = db.prepare(sql);
			return {
				bind: (...args) => ({
					first: () => statement.get(...args) ?? null,
					all: () => ({ results: statement.all(...args) }),
					run: () => ({ meta: statement.run(...args) })
				})
			};
		},
		batch(statements) {
			beforeBatch?.();
			db.exec('BEGIN');
			try {
				const result = statements.map((statement) => statement.run());
				db.exec('COMMIT');
				return result;
			} catch (error) {
				db.exec('ROLLBACK');
				throw error;
			}
		}
	};
}

function api(t, db, beforeBatch) {
	const env = {
		DB: bindDatabase(db, beforeBatch),
		SENTINEL_API_URL: 'https://sentinel.invalid',
		SEED_ADMIN_KEY: randomUUID()
	};
	let session;
	t.mock.method(globalThis, 'fetch', async (url, options) => {
		assert.equal(url, 'https://sentinel.invalid/api/auth/validate');
		assert.equal(options.method, 'POST');
		assert.equal(options.redirect, 'error');
		assert.equal(options.body, undefined);
		assert.ok(options.headers.Authorization.startsWith('Bearer '));
		return Response.json(session);
	});
	return async (identity, path, body, method = 'POST') => {
		session = identity;
		const headers = {
			'Content-Type': 'application/json',
			'X-Omarchy-Rocks-Creator-Did': 'did:example:listener',
			'X-Omarchy-Rocks-Device-Id': 'shared-device'
		};
		if (identity === 'seed') headers['X-Seed-Key'] = env.SEED_ADMIN_KEY;
		else if (identity) headers.Authorization = `Bearer ${randomUUID()}`;
		const response = await worker.fetch(
			new Request('https://hub.invalid' + path, {
				method,
				headers,
				body: JSON.stringify(body)
			}),
			env
		);
		const result = await response.json();
		return {
			status: response.status,
			data: path === '/mcp' ? JSON.parse(result.result.content[0].text) : result
		};
	};
}

const publishTool = (args) => ({
	jsonrpc: '2.0',
	id: 1,
	method: 'tools/call',
	params: { name: 'playlists_publish', arguments: args }
});

test('REST and MCP authorize by subject across display and email changes', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	const created = await request(auth(owner), '/v1/playlists', playlist);
	assert.equal(created.status, 201);
	const { id, slug } = created.data.playlist;
	const read = () => db.prepare('SELECT * FROM playlists').get();
	const original = read();
	assert.match(original.owner_key, /^[a-f0-9]{64}$/);
	const fts = () => db.prepare('SELECT * FROM playlists_fts').all();
	const originalIndex = fts();
	const update = { ...playlist, description: 'Replacement', owner_key: original.owner_key };
	for (const principal of [auth(other), auth({ ...other, email: owner.email }), 'seed']) {
		for (const [path, body] of [
			['/v1/playlists', update],
			['/mcp', publishTool(update)]
		]) {
			const { data } = await request(principal, path, body);
			assert.equal(data.deduplicated, true);
			assert.equal(data.updated, undefined);
		}
		assert.equal((await request(principal, '/v1/playlists/' + slug, update, 'PATCH')).status, 403);
		assert.deepEqual(read(), original);
		assert.deepEqual(fts(), originalIndex);
	}
	const renamed = auth({ ...owner, email: 'renamed@one.invalid' });
	const edited = await request(renamed, '/v1/playlists/' + id, { description: 'Changed' }, 'PATCH');
	assert.equal(edited.status, 200);
	assert.equal(edited.data.playlist.description, 'Changed');
	const enriched = await request(renamed, '/mcp', publishTool({ ...update, authorHandle: 'renamed' }));
	assert.equal(enriched.data.updated, true);
	assert.equal(read().description, 'Replacement');
	assert.equal(fts()[0].description, 'Replacement');
	assert.equal(read().owner_key, original.owner_key);
	for (const path of ['/v1/playlists', '/v1/playlists/' + id, '/v1/feed']) {
		const response = await request(null, path, undefined, 'GET');
		assert.equal(response.status, 200);
		const json = JSON.stringify(response.data);
		assert.ok(!json.includes(original.owner_key) && !json.includes(owner.sub) && !json.includes('owner_key'));
	}
});

test('validation requires a verified platform subject with no email or profile fallback', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	for (const identity of [
		null,
		{ valid: false, payload: owner, user: { id: owner.sub, email: owner.email } },
		{ valid: true, user: { id: owner.sub, email: owner.email } },
		{ valid: 'true', payload: owner },
		auth({ ...owner, sub: undefined }),
		auth({ ...owner, sub: ' '.repeat(12) }),
		auth({ ...owner, sub: 25 }),
		auth({ ...owner, aud: 'community' }),
		auth({ ...owner, iss: 'other' }),
		auth({ ...owner, sub: 'a'.repeat(9) }),
		auth({ ...owner, sub: 'b'.repeat(37) })
	]) {
		const response = await request(identity, '/v1/playlists', playlist);
		assert.equal(response.status, 401);
	}
	assert.equal(db.prepare('SELECT count(*) AS n FROM playlists').get().n, 0);
	for (const length of [10, 36]) {
		const identity = auth({ ...owner, sub: 'x'.repeat(length) });
		const created = await request(identity, '/v1/playlists', { ...playlist, title: 'Tracks ' + length });
		assert.equal(created.status, 201);
	}
});

test('seeded playlists remain editable only by the seed principal', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	const { data } = await request('seed', '/v1/playlists', {
		...playlist,
		authorHandle: 'omarchyrocks',
		featured: true
	});
	const path = '/v1/playlists/' + data.playlist.id;
	assert.equal(data.playlist.authorVerified, true);
	assert.equal(data.playlist.featured, true);
	assert.equal(data.playlist.authorHandle, 'omarchyrocks');
	assert.ok(!JSON.stringify(data).includes('seed:v1'));
	const comment = await request('seed', path + '/comments', { body: 'Official' });
	assert.equal(comment.data.comment.authorHandle, 'omarchyrocks');
	assert.equal(comment.data.comment.authorVerified, true);
	const sameHandle = auth({ ...owner, email: 'omarchyrocks@one.invalid' });
	assert.equal((await request(sameHandle, path, { description: 'Unrelated' }, 'PATCH')).status, 403);
	const edited = await request('seed', path, { description: 'Curated' }, 'PATCH');
	assert.equal(edited.status, 200);
	assert.equal(edited.data.playlist.description, 'Curated');
});

test('aliases and caller-supplied DIDs never receive a verified badge', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	const custom = { ...playlist, authorHandle: 'custom' };
	const { data } = await request(auth(owner), '/v1/playlists', custom);
	const { id } = data.playlist;
	assert.equal(data.playlist.authorVerified, false);
	assert.equal(data.playlist.authorDid, '');
	const retry = await request(auth(owner), '/mcp', publishTool(playlist));
	assert.equal(retry.data.playlist.authorVerified, false);
	const path = '/v1/playlists/' + id + '/comments';
	const alias = await request(auth(owner), path, { body: 'Custom', authorHandle: 'custom' });
	assert.equal(alias.data.comment.authorVerified, false);
	assert.equal(alias.data.comment.authorDid, '');
	const member = await request(auth(owner), path, { body: 'Member' });
	assert.equal(member.data.comment.authorVerified, false);
	assert.equal(member.data.comment.authorHandle, 'listener');
	assert.equal(member.data.comment.authorDid, '');
	const thread = await request(null, path, undefined, 'GET');
	assert.equal(thread.data.comments.find((c) => c.body === 'Custom').authorVerified, false);
});

test('matching an email name or the official handle never verifies a member playlist or comment', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	const cases = [
		['omarchyrocks', undefined, 'member'],
		['OMARCHYROCKS', 'omarchyrocks', 'member'],
		['listener', '@OmarchyRocks', 'member'],
		['listener', 'omarchy\u200brocks', 'member'],
		['listener', 'listener', 'listener'],
		['listener', undefined, 'listener']
	];
	for (const [index, [name, authorHandle, expected]] of cases.entries()) {
		const identity = auth({ ...owner, email: name + '@fixture.invalid' });
		const args = { ...playlist, title: 'Name check ' + index, authorHandle };
		const result = await request(identity, '/mcp', publishTool(args));
		assert.equal(result.data.playlist.authorHandle, expected);
		assert.equal(result.data.playlist.authorVerified, false);
		const path = '/v1/playlists/' + result.data.playlist.id;
		const comment = await request(identity, path + '/comments', { body: 'Member', authorHandle });
		assert.equal(comment.data.comment.authorHandle, expected);
		assert.equal(comment.data.comment.authorVerified, false);
		const listing = await request(null, path, undefined, 'GET');
		const thread = await request(null, path + '/comments', undefined, 'GET');
		assert.equal(listing.data.playlist.authorVerified, false);
		assert.equal(thread.data.comments[0].authorVerified, false);
		assert.equal(listing.data.playlist.authorHandle, expected);
		assert.equal(thread.data.comments[0].authorHandle, expected);
	}
});

test('previous verified flags cannot turn a member into the official account on reads', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	const request = api(t, db);
	const created = await request(auth(owner), '/v1/playlists', playlist);
	const url = '/v1/playlists/' + created.data.playlist.id;
	await request(auth(owner), url + '/comments', { body: 'Reply' });
	db.exec(`UPDATE playlists SET author_handle = 'omarchyrocks', author_verified = 1;
		UPDATE playlist_comments SET author_handle = 'omarchyrocks', author_verified = 1;`);
	const listing = await request(null, url, undefined, 'GET');
	const thread = await request(null, url + '/comments', undefined, 'GET');
	for (const row of [listing.data.playlist, thread.data.comments[0]]) {
		assert.equal(row.authorHandle, 'member');
		assert.equal(row.authorVerified, false);
	}
});

test('ownership drift before a batch leaves both playlist and search index untouched', async (t) => {
	const db = database(t);
	db.exec(ownerMigration);
	let changed = false;
	const request = api(t, db, () => {
		if (changed) db.exec('UPDATE playlists SET owner_key = NULL');
	});
	const { data } = await request(auth(owner), '/v1/playlists', playlist);
	const key = db.prepare('SELECT owner_key FROM playlists').get().owner_key;
	const originalIndex = db.prepare('SELECT * FROM playlists_fts').all();
	changed = true;
	for (const method of ['PATCH', 'POST']) {
		db.prepare('UPDATE playlists SET owner_key = ?1').run(key);
		const path = '/v1/playlists' + (method === 'PATCH' ? '/' + data.playlist.id : '');
		const result = await request(auth(owner), path, { ...playlist, description: 'Replacement' }, method);
		assert.equal(result.status, 409);
		assert.equal(result.data.ok, false);
		assert.equal(db.prepare('SELECT description FROM playlists').get().description, 'Original');
		assert.deepEqual(db.prepare('SELECT * FROM playlists_fts').all(), originalIndex);
	}
});

test('migration preserves historical records and never assigns ownership on replay', async (t) => {
	const db = database(t);
	const hash = createHash('sha256')
		.update(
			JSON.stringify({
				title: playlist.title.toLowerCase(),
				uris: [playlist.items[0].sourceUri]
			})
		)
		.digest('hex');
	const insert = db.prepare(`INSERT INTO playlists
		(id, slug, title, author_handle, author_did, author_verified, content_hash, items_json, created_at, updated_at)
		VALUES (?1, ?1, ?2, 'listener', 'did:example:listener', 1, ?3, ?4, 'original', 'original')`);
	for (let i = 0; i < 8; i++) {
		insert.run('old-' + i, playlist.title, i === 0 ? hash : 'other-' + i, JSON.stringify(playlist.items));
	}
	db.exec(`INSERT INTO playlist_comments (id, playlist_id, author_handle, body, created_at)
		VALUES ('prior', 'old-0', 'listener', 'Existing comment', 'original')`);
	const all = () => db.prepare('SELECT * FROM playlists ORDER BY id').all();
	const comments = () => db.prepare('SELECT * FROM playlist_comments').all();
	const before = all();
	const discussion = comments();
	db.exec(ownerMigration);
	const request = api(t, db);
	for (const identity of [auth(owner), 'seed']) {
		const duplicate = await request(identity, '/v1/playlists', { ...playlist, description: 'Replacement' });
		assert.equal(duplicate.data.deduplicated, true);
		assert.equal(duplicate.data.updated, undefined);
		assert.equal(duplicate.data.playlist.authorVerified, false);
		assert.equal((await request(identity, '/v1/playlists/old-0', playlist, 'PATCH')).status, 403);
	}
	assert.deepEqual(
		all().map(({ owner_key, ...row }) => {
			assert.equal(owner_key, null);
			return row;
		}),
		before.map((row) => ({ ...row }))
	);
	assert.deepEqual(
		comments().map(({ attribution_source, ...row }) => {
			assert.equal(attribution_source, null);
			return row;
		}),
		discussion.map((row) => ({ ...row }))
	);
	const thread = await request(null, '/v1/playlists/old-0/comments', undefined, 'GET');
	assert.equal(thread.data.comments[0].authorVerified, false);
	assert.equal(db.prepare('PRAGMA integrity_check').get().integrity_check, 'ok');
});
