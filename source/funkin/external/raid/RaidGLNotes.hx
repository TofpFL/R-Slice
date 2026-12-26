package funkin.external.raid;

import flixel.FlxCamera;
import flixel.FlxG;
import flixel.FlxSprite;
import flixel.graphics.frames.FlxFrame;
import flixel.graphics.tile.FlxDrawBaseItem;
import openfl.Vector;
import openfl.display.BlendMode;
import openfl.display.BitmapData;
import openfl.display.Graphics;
import openfl.display.TriangleCulling;
import openfl.geom.Point;
import lime.utils.DataPointer;
import funkin.Conductor;
import funkin.data.song.SongData.SongNoteData;
import funkin.play.PlayState;
import funkin.play.notes.NoteSprite;
import funkin.play.notes.Strumline;

/**
 * GPU-batched note renderer for `.raid` charts (Phase 5B).
 *
 * Instead of one `NoteSprite` per visible note in the render path, this
 * batches every streamed note into a single `drawTriangles` call per
 * strumline, injected into `camStrumlines`' draw stack at the falling-notes
 * z-position. Note sprites are still built for CPU-side judgement but the
 * `notes` group is hidden from the Flixel draw traversal.
 *
 * NOTE: positions are currently computed on the CPU each frame (same math as
 * `Strumline.updateNotes`/`NoteSprite`). Moving the transform into a custom
 * vertex shader is the Phase 5D follow-up; the batch structure is already in
 * place for it.
 */
class RaidGLNotes
{
	/** Pixels per millisecond of scroll travel (Constants.PIXELS_PER_MS). */
	static var PIXELS_PER_MS:Float = 0.45;
	/** Strumline.INITIAL_OFFSET is -0.275 * 104 = -28.6; note.y subtracts it. */
	static var INITIAL_OFFSET_Y:Float = 28.6;

	public var strumline:Strumline;

	/** Per-note static data, appended as notes enter the stream window. */
	public var times:Array<Float> = [];
	public var dirs:Array<Int> = [];
	/** Engine event uid per note — stable identity for kill tracking. */
	public var uids:Array<Float> = [];
	/** Parallel kill flags — set when the note's sprite is judged. */
	var gdead:Array<Bool> = [];
	/** Parallel flag: entry has a uidToIndex entry. Aggregate/bypass GL
	 *  notes have no SongNoteData and can never be uid-killed, so tracking
	 *  them would flood the map (and every splice rebuild) for nothing. */
	var tracked:Array<Bool> = [];
	/** uid -> index into times[] — O(1) kill lookup. The binary search
	 *  this replaces assumed times[] was sorted, but overlapping REPEAT
	 *  elements can append out-of-order entries; wrong indices meant
	 *  kills landed on the wrong instance (vanishing sprites) or missed
	 *  entirely (notes lingering past the strumline). */
	var uidToIndex:Map<String, Int> = new Map<String, Int>();

	/** Synthetic uid source for notes that somehow lack `raidUid`. */
	static var synthUid:Float = -1e15;

	/** First index that can still be on screen; earlier entries are compacted away. */
	var head:Int = 0;
	/** Mirrors the shader's uKillGrace — notes past strike+grace are dead. */
	public var killGraceMs:Float = 180.0;
	/** Live-window bound that triggers compactDead() — see renderInner. */
	static inline var SWEEP_THRESHOLD:Int = 32768;

	/** Per-direction render constants captured from real NoteSprites. */
	var dirData:Array<RaidGLNotesDir> = [];

	public var drawItem:RaidGLNotesDrawItem;
	var hook:RaidGLNotesHook;

	// ---- Phase 5D: instanced GL backend (CPU path kept as fallback) ----
	/** Renderer slot, -1 = unavailable/disabled. */
	var glHandle:Int = -1;
	var glTried:Bool = false;
	/** Atlas bitmap last uploaded to GL; re-upload on change. */
	var glBitmap:BitmapData = null;
	/** Per-direction constants already pushed to the GL renderer. */
	var glDirSent:Array<Bool> = [false, false, false, false, false, false, false, false];
	/** Env override: RAID_GL_NOTES=0 forces the CPU path. */
	static var glNotesEnv:Null<Bool> = null;
	/** Last uKillGrace pushed to GL — renderInner re-sends on change. */
	var lastSentGrace:Float = -1;
	static var glDebugPrinted:Int = 0;
	static var glDebugPixelDumped:Bool = false;
	/** GL draw is deferred to the canvas's RENDER_OPENGL event — lime
	 *  flushes its own GL work there, so an immediate draw inside
	 *  drawItem.render lands in the wrong render target. */
	var glPending:Bool = false;
	var glListenerCanvas:Dynamic = null;
	var glRenderCb:openfl.events.Event->Void = null;
	// Staged draw params (set in renderInner, consumed by onGLRender).
	var glNow:Float = 0;
	var glPxPerMs:Float = 0;
	var glDirSign:Float = 1;
	var glStrumX:Float = 0;
	var glStrumY:Float = 0;
	var glScrollX:Float = 0;
	var glScrollY:Float = 0;
	var glR00:Float = 1;
	var glR01:Float = 0;
	var glR02:Float = 0;
	var glR10:Float = 0;
	var glR11:Float = 1;
	var glR12:Float = 0;
	var glCullX0:Float = 0;
	var glCullY0:Float = 0;
	var glCullX1:Float = 0;
	var glCullY1:Float = 0;
	// Reused per-frame buffers (avoid realloc).
	var vertices:Vector<Float> = new Vector<Float>();
	var indices:Vector<Int> = new Vector<Int>();
	var uvtData:Vector<Float> = new Vector<Float>();

	public function new(sl:Strumline)
	{
		strumline = sl;
		drawItem = new RaidGLNotesDrawItem(this);
		hook = new RaidGLNotesHook(this);

		// Insert the hook right after the `notes` group so GPU notes draw at
		// the falling-notes z-position (above hold trails, below vwoosh/cover/splash).
		var idx:Int = sl.members.indexOf(sl.notes);
		if (idx >= 0)
			sl.insert(idx + 1, hook);
		else
			sl.add(hook);
	}

	/**
	 * Record a note for GPU batching. Called from `Strumline.updateNotes`
	 * alongside `buildNoteSprite` (sprites remain for judgement).
	 */
	public function addNote(note:SongNoteData, sprite:Null<NoteSprite>):Void
	{
		// Persist a synthetic uid on the note so noteKilled() resolves the
		// same identity later.
		var uid:Float = note.raidUid;
		if (uid < 0) { uid = synthUid -= 1; note.raidUid = uid; }
		addNoteRaw(note.time, note.data, sprite, uid);
	}

	/**
	 * Record a note from primitives — no `SongNoteData` needed. Used for
	 * deferred-materialization records (judge path). `data` is the
	 * strumline data int; direction is derived as `data % KEY_COUNT`.
	 */
	public function addNoteRaw(time:Float, data:Int, sprite:Null<NoteSprite>, uid:Float = -1, track:Bool = true):Void
	{
		var d:Int = data % Strumline.KEY_COUNT;
		times.push(time);
		dirs.push(d);
		if (uid < 0) uid = synthUid -= 1;
		uids.push(uid);
		gdead.push(false);
		tracked.push(track);
		if (track) uidToIndex.set(Std.string(uid), times.length - 1);
		if (dirData[d] == null && sprite == null)
			sprite = strumline.buildDirProbeSprite(d);
		if (sprite != null) captureDir(d, sprite);
		#if (windows && cpp)
		if (glHandle >= 0)
		{
			// Always append — staging indices must stay aligned with
			// times[]/uids[] even when dir constants aren't captured yet
			// (unset dirs produce degenerate zero-area quads = invisible,
			// matching the CPU path's `d == null` skip).
			if (d < glDirSent.length)
			{
				var dd = dirData[d];
				if (dd != null && !glDirSent[d]) { glDirSent[d] = true; pushDirToGL(d, dd); }
			}
			RaidGLSmoke.notesAdd(glHandle, time, d);
		}
		#end
	}

	/**
	 * Called from `Strumline.killNote` when a note's sprite is retired
	 * (hit, missed and scrolled off, or cleaned up). The GPU copy of the
	 * note stops rendering; judgement state stays on the CPU sprite path.
	 */
	public function noteKilled(note:SongNoteData):Void
	{
		if (note == null || note.raidUid == -1) return;
		RaidProf.count("glkill");
		var idx:Int = findUidIndex(note.raidUid, note.time);
		if (idx >= 0)
		{
			gdead[idx] = true;
			#if (windows && cpp)
			if (glHandle >= 0) RaidGLSmoke.notesKill(glHandle, idx);
			#end
		}
		else RaidProf.count("glkmiss");
	}

	/**
	 * Index of the note with engine `uid`. Map lookup — immune to the
	 * out-of-order appends that overlapping repeat elements produce.
	 * `t` is accepted for signature compatibility and ignored (uids are
	 * unique per note).
	 */
	function findUidIndex(uid:Float, t:Float):Int
	{
		var i = uidToIndex.get(Std.string(uid));
		if (i == null) return -1;
		return i;
	}

	public function reset():Void
	{
		times.resize(0);
		dirs.resize(0);
		uids.resize(0);
		gdead.resize(0);
		tracked.resize(0);
		uidToIndex.clear();
		head = 0;
		dirData = [];
		glBitmap = null;
		glPending = false;
		for (i in 0...glDirSent.length) glDirSent[i] = false;
		#if (windows && cpp)
		if (glHandle >= 0) RaidGLSmoke.notesReset(glHandle);
		#end
	}

	/**
	 * Rebuild times[]/dirs[]/uids[]/gdead[]/tracked[] dropping every entry
	 * the shader could no longer show (killed, or past the kill horizon),
	 * then restage the GL instance buffer to match. Unlike the prefix
	 * splice this is order-agnostic, so it also reclaims dead entries
	 * stranded behind out-of-order appends. Survivors are all live, so
	 * the restaged instances need no dead flags.
	 */
	function compactDead(killCut:Float):Void
	{
		var w:Int = 0;
		for (i in 0...times.length)
		{
			if (gdead[i] || times[i] <= killCut) continue;
			if (w != i)
			{
				times[w] = times[i];
				dirs[w] = dirs[i];
				uids[w] = uids[i];
				tracked[w] = tracked[i];
			}
			w++;
		}
		times.resize(w);
		dirs.resize(w);
		uids.resize(w);
		tracked.resize(w);
		gdead.resize(w);
		for (i in 0...w) gdead[i] = false;
		uidToIndex.clear();
		for (j in 0...uids.length)
			if (tracked[j]) uidToIndex.set(Std.string(uids[j]), j);
		head = 0;
		#if (windows && cpp)
		if (glHandle >= 0)
		{
			RaidGLSmoke.notesReset(glHandle);
			for (i in 0...times.length)
				RaidGLSmoke.notesAdd(glHandle, times[i], dirs[i]);
		}
		#end
		RaidProf.count("glsweep");
	}

	function captureDir(d:Int, sprite:Null<NoteSprite>):Void
	{
		if (d < 0 || d >= Strumline.KEY_COUNT || dirData[d] != null || sprite == null) return;
		var frame:FlxFrame = sprite.frame;
		if (frame == null) return;

		var dd = new RaidGLNotesDir();
		dd.u0 = frame.uv.left; dd.v0 = frame.uv.top;
		dd.u1 = frame.uv.right; dd.v1 = frame.uv.bottom;
		dd.fw = frame.frame.width;
		dd.fh = frame.frame.height;
		dd.sx = sprite.scale.x;
		dd.sy = sprite.scale.y;
		dd.ox = sprite.origin.x;
		dd.oy = sprite.origin.y;
		dd.offX = sprite.offset.x;
		dd.offY = sprite.offset.y;

		// sprite.x = strumline.x + laneOff + LANE_CENTER - (fw*sx)/2
		// => world-space x base relative to strumline.x
		dd.xBase = sprite.x - strumline.x;
		dd.bitmap = sprite.frame.parent != null ? sprite.frame.parent.bitmap : null;

		dirData[d] = dd;
	}

	/**
	 * Called from the injected draw item during `camStrumlines.render()`.
	 * Builds view-space quads for every streamed note and submits one
	 * `drawTriangles` batch per strumline.
	 */
	public function render(camera:FlxCamera):Void
	{
		RaidProf.begin("glnotes");
		renderInner(camera);
		RaidProf.end("glnotes");
	}

	function renderInner(camera:FlxCamera):Void
	{
		if (times.length == 0) return;

		// Lazy atlas resolution: all captured dirs should share one bitmap.
		var bitmap:BitmapData = null;
		for (d in dirData)
		{
			if (d != null) { bitmap = d.bitmap; break; }
		}
		if (bitmap == null) return;

		var now:Float = strumline.conductorInUse.getTimeWithDelta();
		var scrollSpeed:Float = strumline.scrollSpeed;
		var pxPerMs:Float = PIXELS_PER_MS * scrollSpeed;

		// The kill horizon is a fixed *pixel* distance past the strumline,
		// not a fixed ms — at high scroll speeds a ms-based grace lets
		// notes travel hundreds of px past the line before the shader
		// clips them (the "flies past the strumline" bug at 16x). The px
		// values reproduce the old 50/30 ms grace at scrollSpeed 1.
		var humanSide:Bool = strumline.isPlayer
			&& !(PlayState.instance != null && PlayState.instance.isBotPlayMode);
		var gracePx:Float = humanSide ? 22.0 : 14.0;
		killGraceMs = pxPerMs > 0.001
			? Math.min(500.0, Math.max(1.0, gracePx / pxPerMs)) : 50.0;
		#if (windows && cpp)
		if (glHandle >= 0 && killGraceMs != lastSentGrace)
		{
			lastSentGrace = killGraceMs;
			RaidGLSmoke.notesSetKillGrace(glHandle, killGraceMs);
		}
		#end

		var dirSign:Float = strumline.isDownscroll ? 1.0 : -1.0;
		var strumX:Float = strumline.x;
		var strumY:Float = strumline.y;
		var scrollX:Float = camera.scroll.x;
		var scrollY:Float = camera.scroll.y;

		// Conservative view-space bounds (view coords are pre-zoom).
		var minX:Float = -512;
		var minY:Float = -512;
		var maxX:Float = camera.viewWidth + 512;
		var maxY:Float = camera.viewHeight + 512;

		// Advance the head past notes beyond the strumline kill horizon.
		// Notes without sprites (aggregate judge records, density bypass)
		// never receive noteKilled(), so without this they would sit in
		// the arrays until the viewport cutoff far below the strumline.
		// The GL shader clips them at the same horizon; gdead keeps the
		// CPU fallback path consistent. times[] is *mostly* sorted —
		// overlapping repeat elements can invert it — so this only
		// guarantees a contiguous dead prefix; stragglers are still
		// shader-killed and get collected on a later pass.
		var killCut:Float = now - killGraceMs;
		while (head < times.length && times[head] <= killCut)
		{
			gdead[head] = true;
			head++;
		}

		// Advance the head past notes that can never be visible again.
		// Notes are time-sorted; a note exits the far side once
		// now - time exceeds the scroll distance covering the viewport.
		var aheadCut:Float = 1e30;
		if (pxPerMs > 0.0001)
		{
			var travel:Float = dirSign > 0
				? (camera.viewHeight + 512 + scrollY - strumY - INITIAL_OFFSET_Y) / pxPerMs
				: (512 + strumY + INITIAL_OFFSET_Y - scrollY) / pxPerMs;
			var cutoff:Float = now - travel;
			var count0:Int = times.length;
			while (head < count0 && times[head] < cutoff)
			{
				head++;
			}
			// Staging bound: dead entries pile up until this splice, and
			// every one is still vertex-shaded + uploaded per frame —
			// 131072 let gldraw hit ~200ms/2s. 8192 keeps the instance
			// count low; the tracked-only map rebuild is cheap enough.
			if (head >= 8192)
			{
				times.splice(0, head);
				dirs.splice(0, head);
				uids.splice(0, head);
				gdead.splice(0, head);
				tracked.splice(0, head);
				#if (windows && cpp)
				if (glHandle >= 0) RaidGLSmoke.notesRemovePrefix(glHandle, head);
				#end
				// Every index shifted down by `head` — rebuild the map
				// from the live uids (also drops stale keys). Only
				// tracked entries get string keys — the dense-section
				// glnotes hotspot was re-stringifying every uid.
				uidToIndex.clear();
				for (j in 0...uids.length)
					if (tracked[j]) uidToIndex.set(Std.string(uids[j]), j);
				head = 0;
			}
			// Ahead cutoff: notes further than the far viewport edge can
			// never be visible this frame. `times` is sorted, so the scan
			// can stop at the first too-far-ahead note instead of walking
			// the whole stream window (Phase CPU opt — was ~85% waste).
			var aheadPx:Float = dirSign > 0
				? (strumY + INITIAL_OFFSET_Y + 576 - scrollY)
				: (camera.viewHeight + 576 + scrollY - strumY - INITIAL_OFFSET_Y);
			aheadCut = now + aheadPx / pxPerMs;
		}
		// Sweep compaction: the prefix splice above only reclaims a
		// contiguous dead head — out-of-order appends (overlapping repeat
		// feeds) stall it, and dead instances then pile up in times[] and
		// the GL instance buffer forever (every staged instance is
		// vertex-shaded each frame; dead ones are only shader-clipped).
		// When the window outgrows the bound, rebuild keeping only entries
		// the shader could still show, then restage GL from scratch.
		if (times.length - head > SWEEP_THRESHOLD)
			compactDead(killCut);
		var count:Int = times.length - head;
		RaidProf.count("gln", count);
		if (count <= 0) return;

		// Phase 5D: instanced GL path — zero per-frame vertex work. The
		// actual draw is deferred to the canvas's RENDER_OPENGL event
		// (lime's render pass); here we only stage params and skip the
		// CPU batch. Falls through whenever the renderer isn't ready.
		if (tryGLDraw(camera, now, scrollSpeed, dirSign, strumX, strumY,
				scrollX, scrollY, minX, minY, maxX, maxY)) return;

		vertices.length = 0;
		indices.length = 0;
		uvtData.length = 0;

		var vi:Int = 0;
		var it:Int = 0;

		for (k in 0...count)
		{
			var i:Int = head + k;
			if (times[i] > aheadCut) break;
			it++;
			// Same self-expiry the GL shader applies — the head-advance
			// only covers a contiguous dead prefix, so stragglers past
			// the kill horizon need a per-note check or they scroll
			// through the strumline forever.
			if (times[i] <= now - killGraceMs) continue;
			// Dead (judged) notes can only exist near the judgement
			// instant — skip the map lookup for everything else.
			if (times[i] <= now + 500 && gdead[i]) continue;
			var d = dirData[dirs[i]];
			if (d == null || d.bitmap != bitmap) continue;

			var worldX:Float = strumX + d.xBase;
			var worldY:Float = strumY + INITIAL_OFFSET_Y
				+ PIXELS_PER_MS * (now - times[i]) * scrollSpeed * dirSign;

			// View space = world - camera.scroll (scrollFactor = 1).
			var vx:Float = worldX - scrollX;
			var vy:Float = worldY - scrollY;

			// Screen = view - offset + origin + scale*(corner - origin)
			var x0:Float = vx - d.offX + d.ox * (1 - d.sx);
			var y0:Float = vy - d.offY + d.oy * (1 - d.sy);
			var x1:Float = x0 + d.sx * d.fw;
			var y1:Float = y0 + d.sy * d.fh;

			if (x1 < minX || x0 > maxX || y1 < minY || y0 > maxY) continue;

			// TL, TR, BL, BR
			vertices.push(x0, y0, x1, y0, x0, y1, x1, y1);
			uvtData.push(d.u0, d.v0, d.u1, d.v0, d.u0, d.v1, d.u1, d.v1);
			indices.push(vi, vi + 1, vi + 2, vi + 1, vi + 2, vi + 3);
			vi += 4;
		}
		RaidProf.count("glscan", it);

		if (vi == 0) return;
		RaidProf.count("glquad", vi >> 2);

		var g:Graphics = camera.canvas.graphics;
		g.overrideBlendMode(BlendMode.NORMAL);
		g.beginBitmapFill(bitmap, null, true, camera.antialiasing);
		g.drawTriangles(vertices, indices, uvtData, TriangleCulling.NONE);
		g.endFill();
	}

	// ------------------------------------------------------------------
	// Phase 5D instanced GL backend
	// ------------------------------------------------------------------

	#if (windows && cpp)

	/** Lazily create the GL renderer once (needs a current GL context —
	 *  render() runs inside the draw traversal, so it is current here). */
	function tryInitGL():Void
	{
		if (glTried) return;
		glTried = true;
		if (glNotesEnv == null)
			glNotesEnv = Sys.getEnv("RAID_GL_NOTES") != "0";
		if (!glNotesEnv) return;
		// Required: VAO + instancing + divisor. Shader compile is verified
		// inside rs_notes_create (330 with 120 fallback).
		var caps:Int = RaidGLSmoke.caps();
		var need:Int = (1 << 0) | (1 << 1) | (1 << 2);
		if ((caps & need) != need) return;
		glHandle = RaidGLSmoke.notesCreate();
		if (glHandle < 0) glHandle = -1;
		if (glHandle < 0) return;

		// Kill grace is pixel-based and pushed per-frame by renderInner
		// (scroll speed can differ per strumline/song) — nothing to set here.

		// Backfill: notes recorded before the renderer existed.
		for (i in 0...times.length)
		{
			var d:Int = dirs[i];
			if (d < glDirSent.length)
			{
				var dd = dirData[d];
				if (dd != null && !glDirSent[d]) { glDirSent[d] = true; pushDirToGL(d, dd); }
			}
			RaidGLSmoke.notesAdd(glHandle, times[i], d);
		}
		for (i in 0...times.length)
		{
			if (gdead[i]) RaidGLSmoke.notesKill(glHandle, i);
		}
		// Backfilled entries bypassed addNoteRaw — index them for kills.
		for (i in 0...uids.length)
			if (tracked[i]) uidToIndex.set(Std.string(uids[i]), i);
	}

	/** Upload per-direction constants (16-float layout matching the C++ side). */
	function pushDirToGL(d:Int, dd:RaidGLNotesDir):Void
	{
		if (glHandle < 0) return;
		RaidGLSmoke.notesSetDir(glHandle, d,
			dd.fw, dd.fh, dd.sx, dd.sy,
			dd.ox, dd.oy, dd.offX, dd.offY,
			dd.xBase, dd.u0, dd.v0, dd.u1,
			dd.v1, 0, 0, 0);
	}

	/**
	 * Upload the atlas bitmap as a straight-alpha RGBA texture.
	 * `BitmapData.getPixels` unmultiplies, so the GL side premultiplies
	 * in-shader and blends premultiplied — same result as OpenFL.
	 */
	function ensureGLTexture(bitmap:BitmapData):Bool
	{
		if (glHandle < 0 || bitmap == null) return false;
		if (glBitmap == bitmap) return true;
		var rect = new openfl.geom.Rectangle(0, 0, bitmap.width, bitmap.height);
		var ba:openfl.utils.ByteArray = bitmap.getPixels(rect);
		if (ba == null || ba.length < bitmap.width * bitmap.height * 4) return false;
		// getPixels requests ARGB32 → native path writes A,R,G,B bytes
		// (lime RGBA::WriteUInt8). GL wants R,G,B,A — rotate each u32
		// left by one byte. ByteArray is big-endian here, so a BE u32
		// read gives 0xAARRGGBB and writing 0xRRGGBBAA yields R,G,B,A.
		var pxCount:Int = bitmap.width * bitmap.height;
		for (i in 0...pxCount)
		{
			ba.position = i * 4;
			var v:Int = ba.readInt();
			ba.position = i * 4;
			ba.writeInt((v << 8) | (v >>> 24));
		}
		// ByteArray->DataPointer resolves at byteArray.position — reset to
		// 0 or the GL upload reads past the end of the buffer (segfault).
		ba.position = 0;
		if (Sys.getEnv("RAID_GL_DEBUG") == "1" && !glDebugPixelDumped)
		{
			glDebugPixelDumped = true;
			var argb:Int = bitmap.getPixel(0, 0);
			ba.position = 0;
			var b0:Int = ba.readByte();
			var b1:Int = ba.readByte();
			var b2:Int = ba.readByte();
			var b3:Int = ba.readByte();
			Sys.println('RAID-PIX argb=$argb bytes=$b0,$b1,$b2,$b3'
				+ ' len=${ba.length} w=${bitmap.width} h=${bitmap.height}');
		}
		var dp:DataPointer = ba;
		var ptrF:Float = dp;
		if (RaidGLSmoke.notesSetTexture(glHandle, ptrF, bitmap.width, bitmap.height) != 1)
			return false;
		glBitmap = bitmap;
		return true;
	}

	/**
	 * Attempt the instanced draw. Returns true when the GL batch was
	 * submitted; false → caller runs the CPU path.
	 */
	function tryGLDraw(camera:FlxCamera, now:Float, scrollSpeed:Float,
			dirSign:Float, strumX:Float, strumY:Float,
			scrollX:Float, scrollY:Float,
			minX:Float, minY:Float, maxX:Float, maxY:Float):Bool
	{
		tryInitGL();
		if (glHandle < 0) return false;

		// Atlas: same rule as the CPU path — first non-null dirData bitmap.
		var bitmap:BitmapData = null;
		for (d in dirData)
		{
			if (d != null) { bitmap = d.bitmap; break; }
		}
		if (bitmap == null) return false;
		// Dirs whose bitmap differs can't be drawn by this single-texture
		// batch — mirror the CPU path's skip by leaving them dead.
		for (d in dirData)
			if (d != null && d.bitmap != bitmap) return false;
		if (!ensureGLTexture(bitmap)) return false;

		// View -> device-px affine, probed through the canvas transform so
		// camera zoom, scrollRect offsets and scaleMode are all captured.
		var cv = camera.canvas;
		if (cv == null) return false;
		var m:openfl.geom.Matrix = cv.transform.concatenatedMatrix;
		// dev = M * viewPoint, M = canvas world transform (concatenated).
		glR00 = m.a; glR01 = m.c; glR02 = m.tx;
		glR10 = m.b; glR11 = m.d; glR12 = m.ty;
		glNow = now;
		glPxPerMs = PIXELS_PER_MS * scrollSpeed;
		glDirSign = dirSign;
		glStrumX = strumX; glStrumY = strumY;
		glScrollX = scrollX; glScrollY = scrollY;
		glCullX0 = minX; glCullY0 = minY; glCullX1 = maxX; glCullY1 = maxY;

		// Stage the draw for the canvas's RENDER_OPENGL event — that fires
		// inside lime's GL render pass with the correct target/viewport.
		glPending = true;
		if (glListenerCanvas != cv)
		{
			if (glListenerCanvas != null && glRenderCb != null)
				glListenerCanvas.removeEventListener(openfl.events.RenderEvent.RENDER_OPENGL, glRenderCb);
			if (glRenderCb == null) glRenderCb = onGLRender;
			cv.addEventListener(openfl.events.RenderEvent.RENDER_OPENGL, glRenderCb);
			glListenerCanvas = cv;
		}
		return true;
	}

	/** Fires during lime's GL render of camera.canvas — GL state here is
	 *  the same target/viewport the canvas graphics batch just drew into. */
	function onGLRender(e:openfl.events.Event):Void
	{
		if (!glPending || glHandle < 0) return;
		glPending = false;
		RaidProf.begin("gldraw");
		RaidGLSmoke.notesDraw(glHandle,
			glNow, glPxPerMs, glDirSign,
			glStrumX, glStrumY, glScrollX, glScrollY,
			glR00, glR01, glR02, glR10, glR11, glR12,
			glCullX0, glCullY0, glCullX1, glCullY1);
		RaidProf.end("gldraw");
	}

	#else

	function tryInitGL():Void {}
	function pushDirToGL(d:Int, dd:RaidGLNotesDir):Void {}
	function ensureGLTexture(bitmap:BitmapData):Bool { return false; }
	function tryGLDraw(camera:FlxCamera, now:Float, scrollSpeed:Float,
			dirSign:Float, strumX:Float, strumY:Float,
			scrollX:Float, scrollY:Float,
			minX:Float, minY:Float, maxX:Float, maxY:Float):Bool { return false; }

	#end
}

/** Per-direction constants captured from a representative NoteSprite. */
class RaidGLNotesDir
{
	public var u0:Float = 0;
	public var v0:Float = 0;
	public var u1:Float = 1;
	public var v1:Float = 1;
	public var fw:Float = 0;
	public var fh:Float = 0;
	public var sx:Float = 1;
	public var sy:Float = 1;
	public var ox:Float = 0;
	public var oy:Float = 0;
	public var offX:Float = 0;
	public var offY:Float = 0;
	/** noteSprite.x - strumline.x for this direction. */
	public var xBase:Float = 0;
	public var bitmap:BitmapData;

	public function new() {}
}

/**
 * FlxSprite whose only job is to inject `RaidGLNotesDrawItem` into the
 * strumline camera's draw stack once per frame, at the notes z-position.
 */
@:access(flixel.FlxCamera)
class RaidGLNotesHook extends FlxSprite
{
	var renderer:RaidGLNotes;

	public function new(r:RaidGLNotes)
	{
		renderer = r;
		super();
		visible = true;
		exists = true;
	}

	override public function draw():Void
	{
		for (cam in getCameras())
		{
			var item = renderer.drawItem;
			item.next = null;
			if (cam._headOfDrawStack == null)
				cam._headOfDrawStack = item;
			if (cam._currentDrawItem != null)
				cam._currentDrawItem.next = item;
			cam._currentDrawItem = item;
		}
	}
}

/** Draw-stack item that submits the batched note quads. */
class RaidGLNotesDrawItem extends FlxDrawBaseItem<RaidGLNotesDrawItem>
{
	var renderer:RaidGLNotes;

	public function new(r:RaidGLNotes)
	{
		renderer = r;
		super();
	}

	override public function render(camera:FlxCamera):Void
	{
		renderer.render(camera);
		super.render(camera);
	}
}
