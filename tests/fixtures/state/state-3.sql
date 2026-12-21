-- state.sqlite at schema version 3, with every value Spool reads back from it.
CREATE TABLE kv (key TEXT PRIMARY KEY,value TEXT NOT NULL);
CREATE TABLE profiles (profile_id TEXT PRIMARY KEY,server_id TEXT NOT NULL,server_name TEXT NOT NULL,server_url TEXT NOT NULL,user_id TEXT NOT NULL,user_name TEXT NOT NULL,avatar_tag TEXT NOT NULL,last_used_at INTEGER NOT NULL,created_at INTEGER NOT NULL,needs_authentication INTEGER NOT NULL);
CREATE INDEX profiles_usage ON profiles(last_used_at DESC, created_at ASC);
CREATE TABLE series_track_preferences (account_id TEXT NOT NULL,series_id TEXT NOT NULL,kind TEXT NOT NULL,track_key TEXT NOT NULL,occurrence INTEGER NOT NULL,forced INTEGER NOT NULL,PRIMARY KEY(account_id, series_id, kind));
INSERT INTO kv VALUES('state/accountSaved','1');
INSERT INTO kv VALUES('providers/accounts/2','{"format":2,"accounts":[{"id":"0123abcd-0000-4000-8000-000000000001","module":"fixture.native","key":"user-1@server-1","group":"server-1","label":"Viewer","detail":"Example Server","enabled":true,"origins":["https://media.example"],"lastUsed":1700000000000}],"activationOptions":{},"startup":{},"networkProfiles":{},"networkEndpoints":{},"lanApproved":["fixture.native"]}');
INSERT INTO kv VALUES('providers/origins/1','{"fixture.store":{"channel":"url","feed":"https://store.example/spool-provider.json","installedAt":1700000000000,"previousVersion":"1.0.0","dismissedVersion":"1.2.0"}}');
INSERT INTO kv VALUES('playback/localQueue','{"version":1,"currentIndex":1,"shuffled":true,"repeatMode":"RepeatAll","items":[{"id":"0123abcd:a","playlistItemId":"entry-a","userQueued":true},{"id":"0123abcd:b","playlistItemId":"","userQueued":false},{"id":"0123abcd:c","playlistItemId":"entry-c","userQueued":true}],"order":[2,1,0]}');
INSERT INTO kv VALUES('settingsSync/enabled','false');
INSERT INTO kv VALUES('settingsSync/accountId','0123abcd-0000-4000-8000-000000000001');
INSERT INTO kv VALUES('settingsSync/overrides','{}');
INSERT INTO series_track_preferences VALUES('0123abcd-0000-4000-8000-000000000001','0123abcd:show','audio','jpn',1,0);
PRAGMA user_version = 3;
