import {
	MAX_BODY_BYTES,
	buildFtsMatchQuery,
	normalizeTag,
	slugify,
	validateAndNormalizePlaylist,
	validateCommentInput,
	validateRatingInput,
	type PlaylistTrack
} from './validation.ts';

interface Env {
	DB: D1Database;
	PUBLIC_BASE_URL?: string;
	SITE_URL?: string;
	SENTINEL_API_URL?: string;
	SEED_ADMIN_KEY?: string;
}

interface PlaylistRow {
	id: string;
	slug: string;
	title: string;
	subtitle: string;
	description: string;
	genre: string;
	mood: string;
	language: string;
	curator_note: string;
	author_handle: string;
	owner_key: string | null;
	author_did: string;
	author_device_id: string;
	author_verified: number;
	tags_json: string;
	source_domains_json: string;
	items_json: string;
	track_count: number;
	total_duration_sec: number;
	cover_url: string;
	content_hash: string;
	share_uri: string;
	imports_count: number;
	upvotes_count: number;
	rating_avg: number;
	rating_count: number;
	comment_count: number;
	featured: number;
	featured_rank: number;
	created_at: string;
	updated_at: string;
}

interface CommentRow {
	id: string;
	playlist_id: string;
	attribution_source: string | null;
	author_handle: string;
	author_did: string;
	author_device_id: string;
	author_verified: number;
	body: string;
	created_at: string;
}

interface AuthorizedIdentity {
	ok: true;
	isSeedAdmin: boolean;
	userId: string;
	email: string;
	defaultHandle: string;
	creatorDid: string;
	deviceId: string;
}

type AuthResult =
	| AuthorizedIdentity
	| { ok: false; status: number; error: string; message: string };

const DEFAULT_PUBLIC_BASE_URL = 'https://aimvc-playlists-api.nexartis.workers.dev';

const CORS_HEADERS: Record<string, string> = {
	'Access-Control-Allow-Origin': '*',
	'Access-Control-Allow-Methods': 'GET, POST, PATCH, OPTIONS',
	'Access-Control-Allow-Headers':
		'Content-Type, Authorization, X-Seed-Key, X-Omarchy-Rocks-Device-Id, X-Omarchy-Rocks-Creator-Did, X-AIMVC-Device-Id, X-AIMVC-Creator-Did, Mcp-Session-Id',
	'Access-Control-Max-Age': '86400'
};

function jsonResponse(
	payload: unknown,
	status = 200,
	extraHeaders?: Record<string, string>
): Response {
	return new Response(JSON.stringify(payload), {
		status,
		headers: {
			'Content-Type': 'application/json; charset=utf-8',
			'Cache-Control': 'no-store',
			...CORS_HEADERS,
			...extraHeaders
		}
	});
}

async function sha256Hex(input: string): Promise<string> {
	const bytes = new TextEncoder().encode(input);
	const digest = await crypto.subtle.digest('SHA-256', bytes);
	return Array.from(new Uint8Array(digest))
		.map((b) => b.toString(16).padStart(2, '0'))
		.join('');
}

const SEED_HANDLE = 'omarchyrocks';
const SEED_OWNER_KEY = 'seed:v1';

// The seed namespace is disjoint from the hexadecimal account digests.
async function playlistOwnerKey(auth: AuthorizedIdentity): Promise<string> {
	if (auth.isSeedAdmin) return SEED_OWNER_KEY;
	return sha256Hex(JSON.stringify(['playlist-owner/v1', 'sentinel', auth.userId]));
}

function memberHandle(handle: string): string {
	// Sentinel verifies the private account, not a public display name. Reserve
	// the official name even if an email or alias changes case or adds spacing.
	const normalized = handle.normalize('NFKC').toLowerCase().replace(/[^a-z0-9]/g, '');
	return normalized === SEED_HANDLE ? 'member' : handle;
}

function attribution(auth: AuthorizedIdentity, displayHandle: string) {
	const handle = displayHandle || auth.defaultHandle;
	if (!auth.isSeedAdmin) return { handle: memberHandle(handle), verified: false };
	return { handle, verified: handle === SEED_HANDLE };
}

function randomId(prefix: string): string {
	const bytes = new Uint8Array(6);
	crypto.getRandomValues(bytes);
	const token = Array.from(bytes)
		.map((b) => b.toString(36).padStart(2, '0'))
		.join('')
		.slice(0, 10);
	return `${prefix}_${token}`;
}

function safeJsonArray<T>(raw: string): T[] {
	try {
		const parsed = JSON.parse(raw);
		return Array.isArray(parsed) ? (parsed as T[]) : [];
	} catch {
		return [];
	}
}

function cleanHeaderValue(raw: string | null, maxLen: number): string {
	if (!raw) return '';
	return raw.trim().replace(/[\r\n\u0000-\u001F\u007F]/g, '').slice(0, maxLen);
}

function stripTrailingSlashes(value: string): string {
	let end = value.length;
	while (end > 0 && value.charCodeAt(end - 1) === 47) {
		end--;
	}
	return end === value.length ? value : value.slice(0, end);
}

function serializePlaylist(row: PlaylistRow, includeItems: boolean, baseUrl: string) {
	const tags = safeJsonArray<string>(row.tags_json);
	const sourceDomains = safeJsonArray<string>(row.source_domains_json);
	const base = stripTrailingSlashes(baseUrl);
	const official = row.owner_key === SEED_OWNER_KEY && row.author_handle === SEED_HANDLE;
	const obj: Record<string, unknown> = {
		id: row.id,
		slug: row.slug,
		title: row.title,
		subtitle: row.subtitle || '',
		description: row.description || '',
		genre: row.genre || '',
		mood: row.mood || '',
		language: row.language || 'en',
		curatorNote: row.curator_note || '',
		authorHandle: official ? SEED_HANDLE : memberHandle(row.author_handle),
		authorDid: row.author_did || '',
		authorVerified: official && row.author_verified === 1,
		tags,
		sourceDomains,
		trackCount: row.track_count,
		totalDurationSec: row.total_duration_sec,
		coverUrl: row.cover_url,
		shareUri: row.share_uri,
		importsCount: row.imports_count,
		upvotesCount: row.upvotes_count,
		ratingAvg: Number((row.rating_avg ?? 0).toFixed(2)),
		ratingCount: row.rating_count ?? 0,
		commentCount: row.comment_count ?? 0,
		featured: row.featured === 1,
		featuredRank: row.featured_rank ?? 0,
		createdAt: row.created_at,
		updatedAt: row.updated_at,
		url: `${base}/v1/playlists/${row.id}`
	};
	if (includeItems) {
		obj.items = safeJsonArray<PlaylistTrack>(row.items_json);
	}
	return obj;
}

function serializeComment(row: CommentRow) {
	const official = row.attribution_source === 'seed' && row.author_handle === SEED_HANDLE;
	return {
		id: row.id,
		playlistId: row.playlist_id,
		authorHandle: official ? SEED_HANDLE : memberHandle(row.author_handle),
		authorDid: row.author_did || '',
		authorVerified: official && row.author_verified === 1,
		body: row.body,
		createdAt: row.created_at
	};
}

async function checkRateLimit(
	db: D1Database,
	action: string,
	subject: string,
	maxPerHour: number
): Promise<boolean> {
	const nowSec = Math.floor(Date.now() / 1000);
	const hourBucket = Math.floor(nowSec / 3600);
	const hash = (await sha256Hex(`${action}:${subject}:${hourBucket}`)).slice(0, 24);
	const bucketKey = `${action}:${hourBucket}:${hash}`;
	const expiresAt = (hourBucket + 2) * 3600;

	const existing = await db
		.prepare('SELECT count FROM rate_limits WHERE bucket_key = ?1')
		.bind(bucketKey)
		.first<{ count: number }>();

	if (existing && existing.count >= maxPerHour) {
		return false;
	}

	await db
		.prepare(
			'INSERT INTO rate_limits (bucket_key, count, expires_at) VALUES (?1, 1, ?2) ON CONFLICT(bucket_key) DO UPDATE SET count = count + 1'
		)
		.bind(bucketKey, expiresAt)
		.run();

	if ((nowSec & 15) === 0) {
		await db.prepare('DELETE FROM rate_limits WHERE expires_at < ?1').bind(nowSec).run();
	}
	return true;
}

/**
 * Enforces ecosystem participation: write actions (publish, edit, rate, upvote, comment)
 * require either a valid Sentinel Bearer JWT from an enrolled Omarchy machine / signed-in
 * Sentinel session, or an official SEED_ADMIN_KEY header for curated first-release seeding.
 */
async function requireAuthorizedIdentity(
	opts: {
		authHeader: string | null;
		seedKey: string | null;
		deviceIdHeader: string | null;
		creatorDidHeader: string | null;
	},
	env: Env
): Promise<AuthResult> {
	const deviceId = cleanHeaderValue(opts.deviceIdHeader, 128);

	if (env.SEED_ADMIN_KEY && opts.seedKey && opts.seedKey === env.SEED_ADMIN_KEY) {
		return {
			ok: true,
			isSeedAdmin: true,
			userId: 'seed-admin',
			email: 'curator@omarchyrocks.com',
			defaultHandle: SEED_HANDLE,
			creatorDid: 'did:webvh:prod.ocmeregistry.com:showrunner:c26u',
			deviceId: deviceId || 'seed-admin'
		};
	}

	if (!opts.authHeader || !opts.authHeader.startsWith('Bearer ')) {
		return {
			ok: false,
			status: 401,
			error: 'enrollment_required',
			message:
				'Connect your enrolled Omarchy machine or sign in with Sentinel to share, rate, or comment on playlists.'
		};
	}

	const token = opts.authHeader.slice(7).trim();
	if (token.length < 20) {
		return {
			ok: false,
			status: 401,
			error: 'invalid_token',
			message: 'Invalid authorization token. Sign in or re-enroll your machine to participate.'
		};
	}

	const sentinelBase = stripTrailingSlashes(
		env.SENTINEL_API_URL || 'https://sentinel.ocmeregistry.com'
	);
	const apiBase = sentinelBase.endsWith('/api') ? sentinelBase : `${sentinelBase}/api`;

	try {
		const resp = await fetch(`${apiBase}/auth/validate`, {
			method: 'POST',
			redirect: 'error',
			headers: {
				Authorization: `Bearer ${token}`
			}
		});
		if (!resp.ok) {
			return {
				ok: false,
				status: 401,
				error: 'session_invalid',
				message: 'Your Sentinel session is invalid or expired. Sign in or re-enroll your machine.'
			};
		}
		const data = (await resp.json()) as {
			valid?: boolean;
			payload?: { sub?: unknown; email?: unknown; iss?: unknown; aud?: unknown };
		};
		// Sentinel POST /api/auth/validate returns a verified platform identity.
		// Match userIdSchema and identityTokenSchema at the issuer. Neither an
		// email nor an unverified profile is a substitute for its subject.
		const { sub: userId, email, iss, aud } = data?.payload ?? {};
		if (
			data?.valid !== true ||
			iss !== 'nexartis' ||
			aud !== 'nexartis' ||
			typeof userId !== 'string' ||
			userId.length < 10 ||
			userId.length > 36 ||
			/\s/.test(userId) ||
			typeof email !== 'string' ||
			!email.trim()
		) {
			return {
				ok: false,
				status: 401,
				error: 'session_invalid',
				message: 'Verified session did not include an account identity.'
			};
		}

		const defaultHandle = memberHandle(
			email.split('@')[0].replace(/[^a-zA-Z0-9._-]/g, '').slice(0, 32) || 'member'
		);

		return {
			ok: true,
			isSeedAdmin: false,
			userId,
			email: email.toLowerCase(),
			defaultHandle,
			// Sentinel proves account identity, not a caller-supplied creator DID.
			creatorDid: '',
			deviceId
		};
	} catch {
		return {
			ok: false,
			status: 503,
			error: 'auth_unavailable',
			message: 'Unable to reach Sentinel authentication right now. Please try again.'
		};
	}
}

async function queryPlaylists(
	env: Env,
	params: {
		q?: string;
		tag?: string;
		genre?: string;
		mood?: string;
		featuredOnly?: boolean;
		sort?: string;
		since?: string;
		limit?: number;
		offset?: number;
		includeItems?: boolean;
	}
) {
	const limit = Math.max(1, Math.min(50, Math.floor(params.limit ?? 24)));
	const offset = Math.max(0, Math.floor(params.offset ?? 0));
	const q = (params.q ?? '').trim();
	const tag = normalizeTag(params.tag ?? '');
	const genre = (params.genre ?? '').trim();
	const mood = (params.mood ?? '').trim();
	const since = (params.since ?? '').trim();
	const sort = (params.sort ?? 'featured').toLowerCase();

	const orderSql =
		sort === 'popular'
			? 'p.upvotes_count DESC, p.rating_avg DESC, p.imports_count DESC, p.created_at DESC'
			: sort === 'rating'
				? 'p.rating_avg DESC, p.rating_count DESC, p.imports_count DESC, p.created_at DESC'
				: sort === 'imports'
					? 'p.imports_count DESC, p.created_at DESC'
					: sort === 'recent'
						? 'p.created_at DESC'
						: 'p.featured DESC, CASE WHEN p.featured = 1 AND p.featured_rank > 0 THEN p.featured_rank ELSE 999 END ASC, p.rating_avg DESC, p.created_at DESC';

	const ftsQuery = buildFtsMatchQuery(q);
	const where: string[] = [];
	const binds: unknown[] = [];

	let fromSql = 'FROM playlists p';
	if (ftsQuery) {
		fromSql = 'FROM playlists p INNER JOIN playlists_fts f ON f.playlist_id = p.id';
		binds.push(ftsQuery);
		where.push(`playlists_fts MATCH ?${binds.length}`);
	}

	if (params.featuredOnly) {
		where.push('p.featured = 1');
	}

	if (tag) {
		binds.push(`%"${tag}"%`);
		where.push(`p.tags_json LIKE ?${binds.length}`);
	}

	if (genre) {
		binds.push(genre.toLowerCase());
		where.push(`LOWER(p.genre) = ?${binds.length}`);
	}

	if (mood) {
		binds.push(mood.toLowerCase());
		where.push(`LOWER(p.mood) = ?${binds.length}`);
	}

	if (since) {
		binds.push(since);
		where.push(`p.updated_at > ?${binds.length}`);
	}

	const whereSql = where.length > 0 ? `WHERE ${where.join(' AND ')}` : '';
	binds.push(limit, offset);

	const sql = `SELECT p.* ${fromSql} ${whereSql} ORDER BY ${orderSql} LIMIT ?${binds.length - 1} OFFSET ?${binds.length}`;
	const result = await env.DB.prepare(sql)
		.bind(...binds)
		.all<PlaylistRow>();

	const baseUrl = env.PUBLIC_BASE_URL || DEFAULT_PUBLIC_BASE_URL;
	const playlists = (result.results ?? []).map((row) =>
		serializePlaylist(row, Boolean(params.includeItems), baseUrl)
	);

	return {
		ok: true,
		playlists,
		count: playlists.length,
		limit,
		offset
	};
}

async function getPlaylistByIdOrSlug(env: Env, idOrSlug: string): Promise<PlaylistRow | null> {
	return await env.DB.prepare('SELECT * FROM playlists WHERE id = ?1 OR slug = ?1 LIMIT 1')
		.bind(idOrSlug)
		.first<PlaylistRow>();
}

// D1 runs each batch atomically. Recheck the same binding on every statement
// in case ownership changed after the initial lookup and before the batch.
function ftsDeleteStatement(db: D1Database, id: string, ownerKey: string) {
	return db.prepare(
		`DELETE FROM playlists_fts WHERE playlist_id = ?1
		 AND EXISTS (SELECT 1 FROM playlists WHERE id = ?1 AND owner_key = ?2)`
	).bind(id, ownerKey);
}

function ftsInsertStatement(
	db: D1Database,
	id: string,
	ownerKey: string,
	data: {
		title: string;
		subtitle: string;
		description: string;
		genre: string;
		mood: string;
		curatorNote: string;
		tags: string[];
		authorHandle: string;
		items: PlaylistTrack[];
	}
) {
	const trackTitlesText = data.items.map((t) => `${t.title} ${t.creator}`).join(' ');
	return db
		.prepare(
			`INSERT INTO playlists_fts (
				playlist_id, title, subtitle, description, genre, mood, curator_note,
				tags_text, author_handle, track_titles_text
			) SELECT ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10
			  FROM playlists WHERE id = ?1 AND owner_key = ?11`
		)
		.bind(
			id,
			data.title,
			data.subtitle,
			data.description,
			data.genre,
			data.mood,
			data.curatorNote,
			data.tags.join(' '),
			data.authorHandle,
			trackTitlesText,
			ownerKey
		);
}

async function publishPlaylistCore(
	env: Env,
	body: unknown,
	opts: {
		ip: string;
		authHeader: string | null;
		seedKey: string | null;
		deviceIdHeader: string | null;
		creatorDidHeader: string | null;
	}
): Promise<{ status: number; payload: Record<string, unknown> }> {
	const auth = await requireAuthorizedIdentity(opts, env);
	if (!auth.ok) {
		return { status: auth.status, payload: { ok: false, error: auth.error, message: auth.message } };
	}

	if (!auth.isSeedAdmin) {
		const allowed = await checkRateLimit(env.DB, 'publish', `${auth.userId}:${opts.ip}`, 25);
		if (!allowed) {
			return {
				status: 429,
				payload: {
					ok: false,
					error: 'rate_limited',
					message: 'Too many playlists shared recently. Try again shortly.'
				}
			};
		}
	}

	const parsed = validateAndNormalizePlaylist(body);
	if (!parsed.ok) {
		return {
			status: 400,
			payload: { ok: false, error: 'validation_error', message: parsed.error }
		};
	}

	const data = parsed.data;
	const canonicalForHash = JSON.stringify({
		title: data.title.toLowerCase(),
		uris: data.items.map((it) => it.sourceUri)
	});
	const contentHash = await sha256Hex(canonicalForHash);
	const ownerKey = await playlistOwnerKey(auth);
	const baseUrl = env.PUBLIC_BASE_URL || DEFAULT_PUBLIC_BASE_URL;
	const { handle: authorHandle, verified } = attribution(auth, data.authorHandle);
	const nowIso = new Date().toISOString();
	const tagsJson = JSON.stringify(data.tags);
	const domainsJson = JSON.stringify(data.sourceDomains);
	const itemsJson = JSON.stringify(data.items);
	const featuredFlag = auth.isSeedAdmin && data.featured ? 1 : 0;
	const featuredRank = auth.isSeedAdmin ? data.featuredRank : 0;

	const existing = await env.DB.prepare('SELECT * FROM playlists WHERE content_hash = ?1 LIMIT 1')
		.bind(contentHash)
		.first<PlaylistRow>();

	if (existing) {
		if (existing.owner_key === ownerKey) {
			const [write] = await env.DB.batch([
				env.DB.prepare(
					`UPDATE playlists SET
						subtitle = ?2, description = ?3, genre = ?4, mood = ?5, language = ?6,
						curator_note = ?7, tags_json = ?8, source_domains_json = ?9, items_json = ?10,
						track_count = ?11, total_duration_sec = ?12, cover_url = ?13, share_uri = CASE WHEN ?14 != '' THEN ?14 ELSE share_uri END,
						featured = CASE WHEN ?15 = 1 THEN 1 ELSE featured END,
						featured_rank = CASE WHEN ?15 = 1 THEN ?16 ELSE featured_rank END,
						updated_at = ?17
					WHERE id = ?1 AND owner_key = ?18`
				).bind(
					existing.id,
					data.subtitle,
					data.description,
					data.genre,
					data.mood,
					data.language,
					data.curatorNote,
					tagsJson,
					domainsJson,
					itemsJson,
					data.trackCount,
					data.totalDurationSec,
					data.coverUrl,
					data.shareUri,
					featuredFlag,
					featuredRank,
					nowIso,
					ownerKey
				),
				ftsDeleteStatement(env.DB, existing.id, ownerKey),
				ftsInsertStatement(env.DB, existing.id, ownerKey, {
					title: existing.title,
					subtitle: data.subtitle,
					description: data.description,
					genre: data.genre,
					mood: data.mood,
					curatorNote: data.curatorNote,
					tags: data.tags,
					authorHandle: existing.author_handle,
					items: data.items
				})
			]);
			if (write?.meta?.changes !== 1) {
				return { status: 409, payload: { ok: false, error: 'playlist_changed' } };
			}
			const updated = await getPlaylistByIdOrSlug(env, existing.id);
			return {
				status: 200,
				payload: {
					ok: true,
					created: false,
					updated: true,
					deduplicated: true,
					playlist: serializePlaylist(updated ?? existing, true, baseUrl)
				}
			};
		}

		return {
			status: 200,
			payload: {
				ok: true,
				created: false,
				deduplicated: true,
				playlist: serializePlaylist(existing, true, baseUrl)
			}
		};
	}

	const id = randomId('pl');
	const slugBase = slugify(data.title);
	const slug = `${slugBase}-${id.slice(-4)}`;

	await env.DB.batch([
		env.DB.prepare(
			`INSERT INTO playlists (
				id, slug, title, subtitle, description, genre, mood, language, curator_note,
				author_handle, author_did, author_device_id,
				tags_json, source_domains_json, items_json, track_count, total_duration_sec,
				cover_url, content_hash, share_uri, imports_count, upvotes_count,
				rating_avg, rating_count, comment_count, featured, featured_rank,
				created_at, updated_at, owner_key, author_verified
			) VALUES (
				?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9,
				?10, ?11, ?12,
				?13, ?14, ?15, ?16, ?17,
				?18, ?19, ?20, 0, 0,
				0, 0, 0, ?21, ?22,
				?23, ?23, ?24, ?25
			)`
		).bind(
			id,
			slug,
			data.title,
			data.subtitle,
			data.description,
			data.genre,
			data.mood,
			data.language,
			data.curatorNote,
			authorHandle,
			auth.creatorDid,
			auth.deviceId,
			tagsJson,
			domainsJson,
			itemsJson,
			data.trackCount,
			data.totalDurationSec,
			data.coverUrl,
			contentHash,
			data.shareUri,
			featuredFlag,
			featuredRank,
			nowIso,
			ownerKey,
			verified ? 1 : 0
		),
		ftsInsertStatement(env.DB, id, ownerKey, {
			title: data.title,
			subtitle: data.subtitle,
			description: data.description,
			genre: data.genre,
			mood: data.mood,
			curatorNote: data.curatorNote,
			tags: data.tags,
			authorHandle,
			items: data.items
		})
	]);

	const created = await getPlaylistByIdOrSlug(env, id);
	return {
		status: 201,
		payload: {
			ok: true,
			created: true,
			playlist: created ? serializePlaylist(created, true, baseUrl) : { id, slug }
		}
	};
}

async function ratePlaylistCore(
	env: Env,
	idOrSlug: string,
	body: unknown,
	opts: {
		ip: string;
		authHeader: string | null;
		seedKey: string | null;
		deviceIdHeader: string | null;
		creatorDidHeader: string | null;
	}
): Promise<{ status: number; payload: Record<string, unknown> }> {
	const auth = await requireAuthorizedIdentity(opts, env);
	if (!auth.ok) {
		return { status: auth.status, payload: { ok: false, error: auth.error, message: auth.message } };
	}

	const row = await getPlaylistByIdOrSlug(env, idOrSlug);
	if (!row) {
		return { status: 404, payload: { ok: false, error: 'not_found', message: 'Playlist not found.' } };
	}

	const parsed = validateRatingInput(body);
	if (!parsed.ok) {
		return { status: 400, payload: { ok: false, error: 'validation_error', message: parsed.error } };
	}

	if (!auth.isSeedAdmin) {
		const allowed = await checkRateLimit(env.DB, 'rate', `${auth.userId}:${opts.ip}`, 60);
		if (!allowed) {
			return { status: 429, payload: { ok: false, error: 'rate_limited', message: 'Too many ratings. Try again shortly.' } };
		}
	}

	const raterKey = (await sha256Hex(`rater:${auth.email || auth.userId}`)).slice(0, 32);
	const nowIso = new Date().toISOString();

	await env.DB.prepare(
		`INSERT INTO playlist_ratings (playlist_id, rater_key, rater_handle, rater_did, score, created_at, updated_at)
		 VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?6)
		 ON CONFLICT(playlist_id, rater_key) DO UPDATE SET
		   score = excluded.score,
		   rater_handle = excluded.rater_handle,
		   updated_at = excluded.updated_at`
	)
		.bind(row.id, raterKey, auth.defaultHandle, auth.creatorDid, parsed.score, nowIso)
		.run();

	const agg = await env.DB.prepare(
		'SELECT COUNT(*) AS cnt, COALESCE(AVG(score), 0) AS avg_score FROM playlist_ratings WHERE playlist_id = ?1'
	)
		.bind(row.id)
		.first<{ cnt: number; avg_score: number }>();

	const ratingCount = agg?.cnt ?? 1;
	const ratingAvg = Number((agg?.avg_score ?? parsed.score).toFixed(2));

	await env.DB.prepare(
		'UPDATE playlists SET rating_avg = ?2, rating_count = ?3, updated_at = ?4 WHERE id = ?1'
	)
		.bind(row.id, ratingAvg, ratingCount, nowIso)
		.run();

	return {
		status: 200,
		payload: {
			ok: true,
			playlistId: row.id,
			yourScore: parsed.score,
			ratingAvg,
			ratingCount
		}
	};
}

async function listCommentsCore(env: Env, idOrSlug: string, limit = 30, offset = 0) {
	const row = await getPlaylistByIdOrSlug(env, idOrSlug);
	if (!row) {
		return { status: 404, payload: { ok: false, error: 'not_found', message: 'Playlist not found.' } };
	}
	const safeLimit = Math.max(1, Math.min(50, Math.floor(limit)));
	const safeOffset = Math.max(0, Math.floor(offset));
	const res = await env.DB.prepare(
		'SELECT * FROM playlist_comments WHERE playlist_id = ?1 ORDER BY created_at DESC LIMIT ?2 OFFSET ?3'
	)
		.bind(row.id, safeLimit, safeOffset)
		.all<CommentRow>();

	return {
		status: 200,
		payload: {
			ok: true,
			playlistId: row.id,
			total: row.comment_count ?? 0,
			comments: (res.results ?? []).map(serializeComment)
		}
	};
}

async function addCommentCore(
	env: Env,
	idOrSlug: string,
	body: unknown,
	opts: {
		ip: string;
		authHeader: string | null;
		seedKey: string | null;
		deviceIdHeader: string | null;
		creatorDidHeader: string | null;
	}
): Promise<{ status: number; payload: Record<string, unknown> }> {
	const auth = await requireAuthorizedIdentity(opts, env);
	if (!auth.ok) {
		return { status: auth.status, payload: { ok: false, error: auth.error, message: auth.message } };
	}

	const row = await getPlaylistByIdOrSlug(env, idOrSlug);
	if (!row) {
		return { status: 404, payload: { ok: false, error: 'not_found', message: 'Playlist not found.' } };
	}

	const parsed = validateCommentInput(body);
	if (!parsed.ok) {
		return { status: 400, payload: { ok: false, error: 'validation_error', message: parsed.error } };
	}

	if (!auth.isSeedAdmin) {
		const allowed = await checkRateLimit(env.DB, 'comment', `${auth.userId}:${opts.ip}`, 30);
		if (!allowed) {
			return {
				status: 429,
				payload: { ok: false, error: 'rate_limited', message: 'Too many comments recently. Try again shortly.' }
			};
		}
	}

	const id = randomId('cmt');
	const nowIso = new Date().toISOString();
	const { handle: authorHandle, verified } = attribution(auth, parsed.data.authorHandle);

	await env.DB.batch([
		env.DB.prepare(
			`INSERT INTO playlist_comments (
				id, playlist_id, author_handle, author_did, author_device_id, author_verified,
				body, created_at, attribution_source
			) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)`
		).bind(
			id, row.id, authorHandle, auth.creatorDid, auth.deviceId, verified ? 1 : 0,
			parsed.data.body, nowIso, auth.isSeedAdmin ? 'seed' : 'sentinel'
		),
		env.DB.prepare(
			'UPDATE playlists SET comment_count = comment_count + 1, updated_at = ?2 WHERE id = ?1'
		).bind(row.id, nowIso)
	]);

	const created = await env.DB.prepare('SELECT * FROM playlist_comments WHERE id = ?1')
		.bind(id)
		.first<CommentRow>();

	return {
		status: 201,
		payload: {
			ok: true,
			playlistId: row.id,
			commentCount: (row.comment_count ?? 0) + 1,
			comment: created
				? serializeComment(created)
				: {
						id,
						playlistId: row.id,
						authorHandle,
						authorDid: auth.creatorDid,
						authorVerified: verified,
						body: parsed.data.body,
						createdAt: nowIso
					}
		}
	};
}

async function queryMonitorFeed(
	env: Env,
	params: { since?: string; tags?: string[]; limit?: number }
) {
	const limit = Math.max(1, Math.min(30, Math.floor(params.limit ?? 15)));
	const since = (params.since ?? '').trim();
	const tags = (params.tags ?? []).map(normalizeTag).filter((t) => t.length >= 2);

	const where: string[] = [];
	const binds: unknown[] = [];

	if (since) {
		binds.push(since);
		where.push(`updated_at > ?${binds.length}`);
	}

	if (tags.length > 0) {
		const tagClauses = tags.map((t) => {
			binds.push(`%"${t}"%`);
			return `tags_json LIKE ?${binds.length}`;
		});
		where.push(`(${tagClauses.join(' OR ')})`);
	}

	const whereSql = where.length > 0 ? `WHERE ${where.join(' AND ')}` : '';
	binds.push(limit);

	const result = await env.DB.prepare(
		`SELECT * FROM playlists ${whereSql} ORDER BY updated_at DESC LIMIT ?${binds.length}`
	)
		.bind(...binds)
		.all<PlaylistRow>();

	const baseUrl = env.PUBLIC_BASE_URL || DEFAULT_PUBLIC_BASE_URL;
	const rows = result.results ?? [];
	const playlists = rows.map((row) => serializePlaylist(row, true, baseUrl));
	const nextCursor = rows.length > 0 ? rows[0].updated_at : since || new Date().toISOString();

	return {
		ok: true,
		since: since || null,
		nextCursor,
		newCount: playlists.length,
		playlists
	};
}

async function queryTopTags(env: Env) {
	const rows = await env.DB.prepare(
		'SELECT tags_json FROM playlists ORDER BY created_at DESC LIMIT 500'
	).all<{ tags_json: string }>();
	const counts = new Map<string, number>();
	for (const row of rows.results ?? []) {
		for (const tag of safeJsonArray<string>(row.tags_json)) {
			counts.set(tag, (counts.get(tag) ?? 0) + 1);
		}
	}
	const tags = Array.from(counts.entries())
		.map(([tag, count]) => ({ tag, count }))
		.sort((a, b) => b.count - a.count || a.tag.localeCompare(b.tag))
		.slice(0, 40);
	return { ok: true, tags };
}

async function queryGenresAndMoods(env: Env) {
	const rows = await env.DB.prepare(
		'SELECT genre, mood FROM playlists ORDER BY featured DESC, created_at DESC LIMIT 500'
	).all<{ genre: string; mood: string }>();
	const genres = new Map<string, number>();
	const moods = new Map<string, number>();
	for (const r of rows.results ?? []) {
		if (r.genre) genres.set(r.genre, (genres.get(r.genre) ?? 0) + 1);
		if (r.mood) moods.set(r.mood, (moods.get(r.mood) ?? 0) + 1);
	}
	return {
		ok: true,
		genres: Array.from(genres.entries())
			.map(([genre, count]) => ({ genre, count }))
			.sort((a, b) => b.count - a.count || a.genre.localeCompare(b.genre)),
		moods: Array.from(moods.entries())
			.map(([mood, count]) => ({ mood, count }))
			.sort((a, b) => b.count - a.count || a.mood.localeCompare(b.mood))
	};
}

// ============================================================================
// Streamable HTTP MCP Endpoint (POST /mcp)
// ============================================================================
const MCP_TOOLS = [
	{
		name: 'playlists_search',
		description:
			'Full-text search community and featured playlists on omarchyrocks.com by keyword, genre, mood, track title, creator, or tag.',
		inputSchema: {
			type: 'object',
			properties: {
				query: { type: 'string', description: 'Search keywords (title, track, artist, genre, mood).' },
				tag: { type: 'string', description: 'Optional single tag filter (e.g. omarchy, e/acc, synthwave).' },
				genre: { type: 'string', description: 'Optional genre filter.' },
				mood: { type: 'string', description: 'Optional mood filter.' },
				featuredOnly: { type: 'boolean', description: 'When true, return only curated featured playlists.' },
				sort: {
					type: 'string',
					enum: ['featured', 'recent', 'rating', 'popular', 'imports'],
					description: 'Sort order (default featured).'
				},
				limit: { type: 'integer', description: 'Max playlists to return (1-30, default 10).' }
			}
		}
	},
	{
		name: 'playlists_get',
		description: 'Fetch a complete community playlist with metadata, ratings, and all playable track URIs by id or slug.',
		inputSchema: {
			type: 'object',
			properties: {
				id: { type: 'string', description: 'Playlist ID (pl_...) or slug.' }
			},
			required: ['id']
		}
	},
	{
		name: 'playlists_monitor_feed',
		description:
			'Monitor the community D1 playlist hub for newly shared or updated playlists since an ISO-8601 cursor.',
		inputSchema: {
			type: 'object',
			properties: {
				since: { type: 'string', description: 'Optional ISO-8601 UTC timestamp cursor.' },
				tags: {
					type: 'array',
					items: { type: 'string' },
					description: 'Optional list of tags to watch (e.g. ["omarchy", "e/acc"]).'
				},
				limit: { type: 'integer', description: 'Max new playlists to return (1-30, default 15).' }
			}
		}
	},
	{
		name: 'playlists_list_tags',
		description: 'List active community playlist tags and counts.',
		inputSchema: { type: 'object', properties: {} }
	},
	{
		name: 'playlists_publish',
		description:
			'Share a curated playlist with rich metadata to the omarchyrocks.com D1 hub. Requires an authorized Sentinel Bearer token.',
		inputSchema: {
			type: 'object',
			properties: {
				title: { type: 'string', description: 'Playlist title (2-120 chars).' },
				subtitle: { type: 'string', description: 'Short subtitle.' },
				description: { type: 'string', description: 'Description of the playlist.' },
				genre: { type: 'string', description: 'Primary genre (e.g. e/acc & Future, Industrial & Goth).' },
				mood: { type: 'string', description: 'Mood/vibe (e.g. Nocturnal, Visionary, Electric).' },
				curatorNote: { type: 'string', description: 'Optional curator note or viewing tip.' },
				authorHandle: { type: 'string', description: 'Creator handle.' },
				tags: { type: 'array', items: { type: 'string' }, description: 'Up to 12 tags.' },
				items: {
					type: 'array',
					description: 'Playable media items with safe public http(s) sourceUri.',
					items: {
						type: 'object',
						properties: {
							title: { type: 'string' },
							creator: { type: 'string' },
							connector: { type: 'string' },
							sourceUri: { type: 'string' },
							durationSec: { type: 'integer' },
							thumbnailUrl: { type: 'string' }
						},
						required: ['title', 'sourceUri']
					}
				}
			},
			required: ['title', 'items']
		}
	},
	{
		name: 'playlists_rate',
		description:
			'Rate a shared community playlist 1-5 stars. Requires an authorized Sentinel Bearer token.',
		inputSchema: {
			type: 'object',
			properties: {
				id: { type: 'string', description: 'Playlist ID or slug.' },
				score: { type: 'integer', description: 'Star rating from 1 to 5.' }
			},
			required: ['id', 'score']
		}
	},
	{
		name: 'playlists_comment',
		description:
			'Post a comment on a shared community playlist. Requires an authorized Sentinel Bearer token.',
		inputSchema: {
			type: 'object',
			properties: {
				id: { type: 'string', description: 'Playlist ID or slug.' },
				body: { type: 'string', description: 'Comment text (2-600 characters).' },
				authorHandle: { type: 'string', description: 'Optional display handle.' }
			},
			required: ['id', 'body']
		}
	}
];

async function handleMcpRequest(request: Request, env: Env, ip: string): Promise<Response> {
	let rpc: { jsonrpc?: string; id?: unknown; method?: string; params?: Record<string, unknown> };
	try {
		rpc = (await request.json()) as typeof rpc;
	} catch {
		return jsonResponse(
			{ jsonrpc: '2.0', id: null, error: { code: -32700, message: 'Parse error' } },
			400
		);
	}

	const id = rpc.id ?? null;
	const method = rpc.method ?? '';

	if (method === 'initialize') {
		return jsonResponse({
			jsonrpc: '2.0',
			id,
			result: {
				protocolVersion: '2025-03-26',
				capabilities: { tools: {} },
				serverInfo: { name: 'omarchyrocks-playlists-mcp', version: '0.2.0' }
			}
		});
	}

	if (method === 'notifications/initialized' || method === 'ping') {
		return jsonResponse({ jsonrpc: '2.0', id, result: {} });
	}

	if (method === 'tools/list') {
		return jsonResponse({ jsonrpc: '2.0', id, result: { tools: MCP_TOOLS } });
	}

	if (method === 'tools/call') {
		const params = rpc.params ?? {};
		const name = typeof params.name === 'string' ? params.name : '';
		const args = (
			params.arguments && typeof params.arguments === 'object' ? params.arguments : {}
		) as Record<string, unknown>;
		const authOpts = {
			ip,
			authHeader: request.headers.get('Authorization'),
			seedKey: request.headers.get('X-Seed-Key'),
			deviceIdHeader:
				request.headers.get('X-Omarchy-Rocks-Device-Id') ?? request.headers.get('X-AIMVC-Device-Id'),
			creatorDidHeader:
				request.headers.get('X-Omarchy-Rocks-Creator-Did') ??
				request.headers.get('X-AIMVC-Creator-Did')
		};

		let toolResult: unknown;
		let isError = false;

		try {
			if (name === 'playlists_search') {
				toolResult = await queryPlaylists(env, {
					q: typeof args.query === 'string' ? args.query : '',
					tag: typeof args.tag === 'string' ? args.tag : '',
					genre: typeof args.genre === 'string' ? args.genre : '',
					mood: typeof args.mood === 'string' ? args.mood : '',
					featuredOnly: args.featuredOnly === true,
					sort: typeof args.sort === 'string' ? args.sort : 'featured',
					limit: typeof args.limit === 'number' ? args.limit : 10,
					includeItems: false
				});
			} else if (name === 'playlists_get') {
				const target = typeof args.id === 'string' ? args.id.trim() : '';
				const row = target ? await getPlaylistByIdOrSlug(env, target) : null;
				if (!row) {
					isError = true;
					toolResult = { ok: false, error: 'not_found' };
				} else {
					toolResult = {
						ok: true,
						playlist: serializePlaylist(row, true, env.PUBLIC_BASE_URL || DEFAULT_PUBLIC_BASE_URL)
					};
				}
			} else if (name === 'playlists_monitor_feed') {
				toolResult = await queryMonitorFeed(env, {
					since: typeof args.since === 'string' ? args.since : '',
					tags: Array.isArray(args.tags)
						? args.tags.filter((t): t is string => typeof t === 'string')
						: [],
					limit: typeof args.limit === 'number' ? args.limit : 15
				});
			} else if (name === 'playlists_list_tags') {
				toolResult = await queryTopTags(env);
			} else if (name === 'playlists_publish') {
				const pub = await publishPlaylistCore(env, args, authOpts);
				isError = pub.status >= 400;
				toolResult = pub.payload;
			} else if (name === 'playlists_rate') {
				const target = typeof args.id === 'string' ? args.id.trim() : '';
				const res = await ratePlaylistCore(env, target, args, authOpts);
				isError = res.status >= 400;
				toolResult = res.payload;
			} else if (name === 'playlists_comment') {
				const target = typeof args.id === 'string' ? args.id.trim() : '';
				const res = await addCommentCore(env, target, args, authOpts);
				isError = res.status >= 400;
				toolResult = res.payload;
			} else {
				return jsonResponse({
					jsonrpc: '2.0',
					id,
					error: { code: -32601, message: `Unknown tool: ${name}` }
				});
			}
		} catch (err) {
			isError = true;
			toolResult = { ok: false, error: err instanceof Error ? err.message : 'Internal tool error' };
		}

		return jsonResponse({
			jsonrpc: '2.0',
			id,
			result: {
				isError,
				content: [{ type: 'text', text: JSON.stringify(toolResult) }]
			}
		});
	}

	return jsonResponse({
		jsonrpc: '2.0',
		id,
		error: { code: -32601, message: `Method not found: ${method}` }
	});
}

async function readJsonBody(
	request: Request
): Promise<{ ok: true; body: unknown } | { ok: false; response: Response }> {
	const cl = Number(request.headers.get('Content-Length') ?? '0');
	if (cl > MAX_BODY_BYTES) {
		return { ok: false, response: jsonResponse({ ok: false, error: 'payload_too_large' }, 413) };
	}
	const rawText = await request.text();
	if (rawText.length > MAX_BODY_BYTES) {
		return { ok: false, response: jsonResponse({ ok: false, error: 'payload_too_large' }, 413) };
	}
	try {
		return { ok: true, body: JSON.parse(rawText) };
	} catch {
		return { ok: false, response: jsonResponse({ ok: false, error: 'invalid_json' }, 400) };
	}
}

export default {
	async fetch(request: Request, env: Env): Promise<Response> {
		if (request.method === 'OPTIONS') {
			return new Response(null, { status: 204, headers: CORS_HEADERS });
		}

		const url = new URL(request.url);
		const path = stripTrailingSlashes(url.pathname) || '/';
		const ip = request.headers.get('CF-Connecting-IP') || '0.0.0.0';
		const authOpts = {
			ip,
			authHeader: request.headers.get('Authorization'),
			seedKey: request.headers.get('X-Seed-Key'),
			deviceIdHeader:
				request.headers.get('X-Omarchy-Rocks-Device-Id') ?? request.headers.get('X-AIMVC-Device-Id'),
			creatorDidHeader:
				request.headers.get('X-Omarchy-Rocks-Creator-Did') ??
				request.headers.get('X-AIMVC-Creator-Did')
		};

		// Root info card
		if (request.method === 'GET' && path === '/') {
			return jsonResponse({
				service: 'aimvc-playlists-api',
				version: '0.2.0',
				ecosystemAuth: 'sentinel-required-for-writes',
				site: env.SITE_URL || 'https://omarchyrocks.com',
				endpoints: {
					health: '/v1/health',
					playlists: '/v1/playlists',
					genres: '/v1/genres',
					feed: '/v1/feed',
					tags: '/v1/tags',
					mcp: '/mcp'
				}
			});
		}

		// Health
		if (request.method === 'GET' && path === '/v1/health') {
			const stats = await env.DB.prepare(
				`SELECT COUNT(*) AS playlists,
				        COALESCE(SUM(track_count), 0) AS tracks,
				        COALESCE(SUM(rating_count), 0) AS ratings,
				        COALESCE(SUM(comment_count), 0) AS comments,
				        COALESCE(SUM(CASE WHEN featured = 1 THEN 1 ELSE 0 END), 0) AS featured
				 FROM playlists`
			).first<{
				playlists: number;
				tracks: number;
				ratings: number;
				comments: number;
				featured: number;
			}>();
			return jsonResponse({
				status: 'ok',
				service: 'aimvc-playlists-api',
				version: '0.2.0',
				db: 'd1',
				ecosystemAuth: true,
				playlists: stats?.playlists ?? 0,
				featured: stats?.featured ?? 0,
				tracks: stats?.tracks ?? 0,
				ratings: stats?.ratings ?? 0,
				comments: stats?.comments ?? 0,
				timestamp: new Date().toISOString()
			});
		}

		// Streamable HTTP MCP endpoint
		if (request.method === 'POST' && path === '/mcp') {
			return handleMcpRequest(request, env, ip);
		}

		// Top tags
		if (request.method === 'GET' && path === '/v1/tags') {
			return jsonResponse(await queryTopTags(env));
		}

		// Genres & moods
		if (request.method === 'GET' && path === '/v1/genres') {
			return jsonResponse(await queryGenresAndMoods(env));
		}

		// Bezz continuous monitoring feed
		if (request.method === 'GET' && path === '/v1/feed') {
			const since = url.searchParams.get('since') ?? '';
			const tagsParam = url.searchParams.get('tags') ?? '';
			const tags = tagsParam ? tagsParam.split(',').filter(Boolean) : [];
			const limit = Number(url.searchParams.get('limit') ?? '15');
			return jsonResponse(await queryMonitorFeed(env, { since, tags, limit }));
		}

		// List / search playlists
		if (request.method === 'GET' && path === '/v1/playlists') {
			const res = await queryPlaylists(env, {
				q: url.searchParams.get('q') ?? '',
				tag: url.searchParams.get('tag') ?? '',
				genre: url.searchParams.get('genre') ?? '',
				mood: url.searchParams.get('mood') ?? '',
				featuredOnly: url.searchParams.get('featured') === '1',
				sort: url.searchParams.get('sort') ?? 'featured',
				since: url.searchParams.get('since') ?? '',
				limit: Number(url.searchParams.get('limit') ?? '24'),
				offset: Number(url.searchParams.get('offset') ?? '0'),
				includeItems: url.searchParams.get('includeItems') === '1'
			});
			return jsonResponse(res);
		}

		// Publish playlist (Authorized enrolled machines / Sentinel sessions ONLY)
		if (request.method === 'POST' && path === '/v1/playlists') {
			const parsedBody = await readJsonBody(request);
			if (!parsedBody.ok) return parsedBody.response;
			const pub = await publishPlaylistCore(env, parsedBody.body, authOpts);
			return jsonResponse(pub.payload, pub.status);
		}

		// Single playlist GET / PATCH / import / upvote / rate / comments
		const singleMatch =
			/^\/v1\/playlists\/([a-zA-Z0-9_-]+)(?:\/(import|upvote|rate|comments))?$/.exec(path);
		if (singleMatch) {
			const idOrSlug = singleMatch[1];
			const subAction = singleMatch[2];
			const baseUrl = env.PUBLIC_BASE_URL || DEFAULT_PUBLIC_BASE_URL;

			if (request.method === 'GET' && subAction === 'comments') {
				const limit = Number(url.searchParams.get('limit') ?? '30');
				const offset = Number(url.searchParams.get('offset') ?? '0');
				const res = await listCommentsCore(env, idOrSlug, limit, offset);
				return jsonResponse(res.payload, res.status);
			}

			if (request.method === 'POST' && subAction === 'comments') {
				const parsedBody = await readJsonBody(request);
				if (!parsedBody.ok) return parsedBody.response;
				const res = await addCommentCore(env, idOrSlug, parsedBody.body, authOpts);
				return jsonResponse(res.payload, res.status);
			}

			if (request.method === 'POST' && subAction === 'rate') {
				const parsedBody = await readJsonBody(request);
				if (!parsedBody.ok) return parsedBody.response;
				const res = await ratePlaylistCore(env, idOrSlug, parsedBody.body, authOpts);
				return jsonResponse(res.payload, res.status);
			}

			const row = await getPlaylistByIdOrSlug(env, idOrSlug);
			if (!row) {
				return jsonResponse({ ok: false, error: 'not_found' }, 404);
			}

			if (request.method === 'GET' && !subAction) {
				return jsonResponse({ ok: true, playlist: serializePlaylist(row, true, baseUrl) });
			}

			if (request.method === 'PATCH' && !subAction) {
				const auth = await requireAuthorizedIdentity(authOpts, env);
				if (!auth.ok) {
					return jsonResponse({ ok: false, error: auth.error, message: auth.message }, auth.status);
				}
				const ownerKey = await playlistOwnerKey(auth);
				if (row.owner_key !== ownerKey) {
					return jsonResponse(
						{ ok: false, error: 'forbidden', message: 'Only the playlist author can edit it.' },
						403
					);
				}
				const parsedBody = await readJsonBody(request);
				if (!parsedBody.ok) return parsedBody.response;
				const mergedBody = {
					title: row.title,
					subtitle: row.subtitle,
					description: row.description,
					genre: row.genre,
					mood: row.mood,
					language: row.language,
					curatorNote: row.curator_note,
					authorHandle: row.author_handle,
					tags: safeJsonArray<string>(row.tags_json),
					items: safeJsonArray<PlaylistTrack>(row.items_json),
					coverUrl: row.cover_url,
					shareUri: row.share_uri,
					featured: row.featured === 1,
					featuredRank: row.featured_rank,
					...(parsedBody.body && typeof parsedBody.body === 'object'
						? (parsedBody.body as Record<string, unknown>)
						: {})
				};
				const parsed = validateAndNormalizePlaylist(mergedBody);
				if (!parsed.ok) {
					return jsonResponse({ ok: false, error: 'validation_error', message: parsed.error }, 400);
				}
				const data = parsed.data;
				const nowIso = new Date().toISOString();
				const [write] = await env.DB.batch([
					env.DB.prepare(
						`UPDATE playlists SET
							title = ?2, subtitle = ?3, description = ?4, genre = ?5, mood = ?6,
							language = ?7, curator_note = ?8, tags_json = ?9, source_domains_json = ?10,
							items_json = ?11, track_count = ?12, total_duration_sec = ?13, cover_url = ?14,
							updated_at = ?15
						WHERE id = ?1 AND owner_key = ?16`
					).bind(
						row.id,
						data.title,
						data.subtitle,
						data.description,
						data.genre,
						data.mood,
						data.language,
						data.curatorNote,
						JSON.stringify(data.tags),
						JSON.stringify(data.sourceDomains),
						JSON.stringify(data.items),
						data.trackCount,
						data.totalDurationSec,
						data.coverUrl,
						nowIso,
						ownerKey
					),
					ftsDeleteStatement(env.DB, row.id, ownerKey),
					ftsInsertStatement(env.DB, row.id, ownerKey, {
						title: data.title,
						subtitle: data.subtitle,
						description: data.description,
						genre: data.genre,
						mood: data.mood,
						curatorNote: data.curatorNote,
						tags: data.tags,
						authorHandle: row.author_handle,
						items: data.items
					})
				]);
				if (write?.meta?.changes !== 1) {
					return jsonResponse({ ok: false, error: 'playlist_changed' }, 409);
				}
				const updated = await getPlaylistByIdOrSlug(env, row.id);
				return jsonResponse({
					ok: true,
					playlist: serializePlaylist(updated ?? row, true, baseUrl)
				});
			}

			if (request.method === 'POST' && subAction === 'import') {
				await env.DB.prepare('UPDATE playlists SET imports_count = imports_count + 1 WHERE id = ?1')
					.bind(row.id)
					.run();
				row.imports_count += 1;
				return jsonResponse({ ok: true, playlist: serializePlaylist(row, true, baseUrl) });
			}

			if (request.method === 'POST' && subAction === 'upvote') {
				const auth = await requireAuthorizedIdentity(authOpts, env);
				if (!auth.ok) {
					return jsonResponse({ ok: false, error: auth.error, message: auth.message }, auth.status);
				}
				const allowed = await checkRateLimit(env.DB, 'upvote', `${auth.userId}:${ip}`, 60);
				if (!allowed) {
					return jsonResponse({ ok: false, error: 'rate_limited' }, 429);
				}
				const voterHash = (await sha256Hex(`vote:${row.id}:${auth.email || auth.userId}`)).slice(
					0,
					32
				);
				const insertRes = await env.DB.prepare(
					'INSERT OR IGNORE INTO playlist_upvotes (playlist_id, voter_hash, created_at) VALUES (?1, ?2, ?3)'
				)
					.bind(row.id, voterHash, new Date().toISOString())
					.run();
				const added = (insertRes.meta?.changes ?? 0) > 0;
				if (added) {
					await env.DB.prepare('UPDATE playlists SET upvotes_count = upvotes_count + 1 WHERE id = ?1')
						.bind(row.id)
						.run();
					row.upvotes_count += 1;
				}
				return jsonResponse({
					ok: true,
					upvoted: added,
					upvotesCount: row.upvotes_count
				});
			}
		}

		return jsonResponse({ ok: false, error: 'not_found' }, 404);
	}
};
