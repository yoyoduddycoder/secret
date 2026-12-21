# YouTube Live Chat (Geode mod)

Overlay showing a YouTube livestream's chat in the bottom-left of the screen.

## Get the .geode file
1. Create a new GitHub repo and push this folder to it.
2. Open the repo's Actions tab -> "Build Mod" -> wait for it to finish.
3. Download the "Build Output" artifact. Inside is `yourname.yt-live-chat.geode`.
4. Put it in `Geometry Dash/geode/mods` and restart the game.

(Or, with the Geode CLI installed: `geode build` locally.)

## Setup in-game
1. Google Cloud Console -> create a project -> enable "YouTube Data API v3" -> Credentials -> Create API key.
2. Mod settings -> paste the key and the stream's URL or video ID.

Default quota is 10,000 units/day; each chat refresh costs about 5, so at the
default 10s refresh you get roughly 5-6 hours per day. Raise "Min seconds between
refreshes" to stretch it.

Edit `developer` and `id` in mod.json before publishing (id format: `name.mod-name`, lowercase).
