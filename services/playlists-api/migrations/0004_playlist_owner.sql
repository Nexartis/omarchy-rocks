-- Handles, device IDs and creator DIDs on historical rows are self-reported.
-- Leave them unowned. Only records created with a verified principal are editable.
ALTER TABLE playlists ADD COLUMN owner_key TEXT;

-- Earlier author_verified values only indicated a signed-in caller.
-- Distinguish new comment attribution without rewriting historical comments.
ALTER TABLE playlist_comments ADD COLUMN attribution_source TEXT;
