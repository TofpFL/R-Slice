package funkin.play.notes;

import flixel.util.FlxSignal.FlxTypedSignal;
import flixel.FlxG;
import funkin.play.notes.NoteVibrationsHandler.NoteStatus;
import funkin.play.notes.notestyle.NoteStyle;
import flixel.group.FlxSpriteGroup;
import flixel.group.FlxSpriteGroup.FlxTypedSpriteGroup;
import flixel.tweens.FlxEase;
import flixel.tweens.FlxTween;
import flixel.util.FlxSort;
import funkin.graphics.FunkinSprite;
import funkin.data.song.SongData.SongNoteData;
import funkin.util.SortUtil;
import funkin.util.GRhythmUtil;
import funkin.play.notes.notekind.NoteKind;
import funkin.play.notes.notekind.NoteKindManager;
import funkin.external.raid.RaidGLNotes;
import funkin.external.raid.RaidNoteJudge;
import funkin.external.raid.RaidProf;
#if (cpp && (windows || android))
import funkin.external.raid.RaidEngine;
#end
import flixel.math.FlxPoint;
#if mobile
import funkin.mobile.input.ControlsHandler;
import funkin.mobile.ui.FunkinHitbox.FunkinHitboxControlSchemes;
#end

/**
 * A group of sprites which handles the receptor, the note splashes, and the notes (with sustains) for a given player.
 */
class Strumline extends FlxSpriteGroup
{
  /**
   * The directions of the notes on the strumline, in order.
   */
  public static final DIRECTIONS:Array<NoteDirection> = [NoteDirection.LEFT, NoteDirection.DOWN, NoteDirection.UP, NoteDirection.RIGHT];

  /**
   * A magic number for the size of the strumline, in pixels.
   */
  public static final STRUMLINE_SIZE:Int = 104;

  /**
   * The spacing between notes on the strumline, in pixels.
   */
  public static final NOTE_SPACING:Int = STRUMLINE_SIZE + 8;

  // Positional fixes for new strumline graphics.
  static final INITIAL_OFFSET:Float = -0.275 * STRUMLINE_SIZE;
  public static final KEY_COUNT:Int = 4;

  /**
   * `notes.members`/`holdNotes.members` are compacted once they exceed
   * this many entries. Dead members beyond `GROUP_DEAD_KEEP` are dropped;
   * the rest stay as `getFirstAvailable` recycle candidates.
   */
  static inline var GROUP_COMPACT_THRESHOLD:Int = 768;
  static inline var GROUP_DEAD_KEEP:Int = 256;
  static final NOTE_SPLASH_CAP:Int = 6;

  public var renderDistanceMs(get, never):Float;

  /**
   * The custom render distance for the strumline.
   * This should be in miliseconds only! Not pixels.
   */
  public var customRenderDistanceMs:Float = 0.0;

  /**
   * Whether to use the custom render distance.
   * If false, the render distance will be calculated based on the screen height.
   */
  public var useCustomRenderDistance:Bool = false;

  function get_renderDistanceMs():Float
  {
    if (useCustomRenderDistance) return customRenderDistanceMs;
    // Screen-travel time scales as 1/scrollSpeed, but the window must
    // never shrink below the judge may-hit horizon — records have to
    // exist ~HIT_WINDOW_MS before note time or inputs hit later notes
    // first (the old clamp at 1x avoided that but left high-scroll
    // charts holding ~16x too many live GL/judge notes).
    var s:Float = scrollSpeed > 0.01 ? scrollSpeed : 0.01;
    var travel:Float = FlxG.height / Constants.PIXELS_PER_MS / s;
    var floor:Float = Constants.HIT_WINDOW_MS * 2.0;
    return travel > floor ? travel : floor;
  }

  /**
   * Whether to play note splashes or not
   * TODO: Make this a setting!
   * IE: Settings.noSplash
   */
  public var showNotesplash:Bool = true;

  /**
   * Whether this strumline is controlled by the player's inputs.
   * False means it's controlled by the opponent or Bot Play.
   */
  public var isPlayer:Bool;

  /**
   * Usually you want to keep this as is, but if you are using a Strumline and
   * playing a sound that has it's own conductor, set this (LatencyState for example)
   */
  public var conductorInUse(get, set):Conductor;

  // Used in-game to control the scroll speed within a song
  public var scrollSpeed:Float = 1.0;

  /**
   * Reset the scroll speed to the current chart's scroll speed.
   */
  public function resetScrollSpeed(?newScrollSpeed:Float):Void
  {
    scrollSpeed = newScrollSpeed ?? PlayState.instance?.currentChart?.scrollSpeed ?? 1.0;
    var mult:Float = Preferences.scrollSpeedMultiplier;
    if (mult > 0) scrollSpeed *= mult;
  }

  var _conductorInUse:Null<Conductor>;

  function get_conductorInUse():Conductor
  {
    if (_conductorInUse == null) return Conductor.instance;
    return _conductorInUse;
  }

  function set_conductorInUse(value:Conductor):Conductor
  {
    return _conductorInUse = value;
  }

  /**
   * Whether the game should auto position notes.
   */
  public var customPositionData:Bool = false;

  /**
   * The notes currently being rendered on the strumline.
   * This group iterates over this every frame to update note positions.
   * The PlayState also iterates over this to calculate user inputs.
   */
  public var notes:FlxTypedSpriteGroup<NoteSprite>;

  /**
   * The hold notes currently being rendered on the strumline.
   * This group iterates over this every frame to update hold note positions.
   * The PlayState also iterates over this to calculate user inputs.
   */
  public var holdNotes:FlxTypedSpriteGroup<SustainTrail>;

  /**
   * A signal that is dispatched when a note is spawned and heading towards the strumline.
   */
  public var onNoteIncoming:FlxTypedSignal<NoteSprite->Void>;

  var background:FunkinSprite;

  /**
   * The strumline notes (the receptors) themselves.
   */
  public var strumlineNotes:FlxTypedSpriteGroup<StrumlineNote>;

  var noteSplashes:FlxTypedSpriteGroup<NoteSplash>;

  /**
   * Hold note covers.
   */
  public var noteHoldCovers:FlxTypedSpriteGroup<NoteHoldCover>;

  var notesVwoosh:FlxTypedSpriteGroup<NoteSprite>;
  var holdNotesVwoosh:FlxTypedSpriteGroup<SustainTrail>;
  final noteStyle:NoteStyle;
  var noteSpacingScale:Float = 1;

  /**
   * The scale of the strumline. Use this to resize it rather than setting the scale directly.
   */
  public var strumlineScale(default, null):FlxPoint;

  #if FEATURE_GHOST_TAPPING
  var ghostTapTimer:Float = 0.0;
  #end

  /**
   * Handles note vibrations for this strumline
   */
  public var noteVibrations:NoteVibrationsHandler = new NoteVibrationsHandler();

  final inArrowControlSchemeMode:Bool = #if mobile (Preferences.controlsScheme == FunkinHitboxControlSchemes.Arrows
    && !ControlsHandler.hasExternalInputDevice) #else false #end;

  /**
   * Whether the strumline is downscroll.
   */
  public var isDownscroll:Bool = #if mobile (Preferences.controlsScheme == FunkinHitboxControlSchemes.Arrows
    && !ControlsHandler.hasExternalInputDevice)
    || #end Preferences.downscroll;

  /**
   * The note data for the song. Should NOT be altered after the song starts (but we alter it in OffsetState :DDD),
   * so we can easily rewind.
   */
  public var noteData:Array<SongNoteData> = [];

  /**
   * The index of the next note to be rendered.
   * This is used to avoid splicing the noteData array, which is slow.
   * It is incremented every time a note is rendered.
   */
  public var nextNoteIndex:Int = -1;

  /**
   * Which engine pend queue this strumline drains: 0 opponent, 1 player,
   * -1 unset (non-raid charts). Set by RaidChartStream.pump each frame.
   * The queue itself lives inside the native engine — records are read
   * directly via RaidEngine.pendPtr/pendCount and dropped via
   * pendConsume, so delivery costs zero per-event Haxe work.
   */
  public var raidSide:Int = -1;

  /**
   * GPU-batched note renderer for `.raid` charts. When set, standard notes
   * are additionally recorded here and drawn as one instanced-style batch;
   * the `notes` sprite group is hidden from the draw traversal (sprites are
   * still built for CPU judgement).
   */
  public var raidGLNotes:Null<RaidGLNotes> = null;

  /**
   * Data-driven judgement tracker for `.raid` charts (Phase 7). When set,
   * standard tap notes are recorded here instead of getting a `NoteSprite`
   * at spawn time; sprites materialize only at the judgement moment.
   */
  public var raidJudge:Null<RaidNoteJudge> = null;

  /** Queue-window diagnostics (ms): oldest queued record time and last
   *  examined record time from the most recent pend drain. -1 = empty. */
  public var raidQHead:Float = -1;
  public var raidQTail:Float = -1;

  /**
   * Density circuit-breaker. When the drained note rate stays above
   * DENSE_BYPASS_NPS notes per song-second for ~500 ms of song time —
   * or a single drain bursts past DENSE_BYPASS_INSTANT logical notes —
   * delivery switches to aggregate run records on BOTH sides: no
   * per-note judge records, no GL staging, no sprites. Sections that
   * dense are unplayable; run records keep stack-linear tallies exact
   * (the note counter still reaches its full count) while frames stay
   * alive instead of flooding into a 1-2 FPS stall.
   */
  static inline var DENSE_BYPASS_NPS:Float = 2048;
  static inline var DENSE_BYPASS_EXIT:Float = 819;
  static inline var DENSE_BYPASS_INSTANT:Int = 32768;
  var denseBypass:Bool = false;
  var denseNotes:Float = 0;
  var denseSpan:Float = 0;
  var densePrevPos:Float = -1;
  /**
   * Windowed GL feeds for bypassed -3 REPEAT elements. The pend element
   * is consumed atomically (all repeats judged up-front as run records),
   * but GL notes are only expanded here as each repeat's time enters the
   * render window — keeps times[] bounded to the visible band.
   */
  var glRepeatFeeds:Array<RaidGLRepeatFeed> = [];

  /**
   * Indicates which keys are pressed for which directions.
   * The direction is pressed as long as at least one key is held,
   * and released when no keys are held.
   */
  var heldKeys:Array<Array<Int>>;

  public static final BACKGROUND_PAD:Int = 16;

  public function new(noteStyle:NoteStyle, isPlayer:Bool, ?scrollSpeed:Float)
  {
    super();

    this.isPlayer = isPlayer;
    this.noteStyle = noteStyle;
    this.showNotesplash = Preferences.noteSplashes;

    this.strumlineNotes = new FlxTypedSpriteGroup<StrumlineNote>();
    this.strumlineNotes.zIndex = 10;
    this.add(this.strumlineNotes);

    // Hold notes are added first so they render behind regular notes.
    this.holdNotes = new FlxTypedSpriteGroup<SustainTrail>();
    this.holdNotes.zIndex = 20;
    this.add(this.holdNotes);

    this.holdNotesVwoosh = new FlxTypedSpriteGroup<SustainTrail>();
    this.holdNotesVwoosh.zIndex = 21;
    this.add(this.holdNotesVwoosh);

    this.notes = new FlxTypedSpriteGroup<NoteSprite>();
    this.notes.zIndex = 30;
    this.add(this.notes);

    this.notesVwoosh = new FlxTypedSpriteGroup<NoteSprite>();
    this.notesVwoosh.zIndex = 31;
    this.add(this.notesVwoosh);

    this.noteHoldCovers = new FlxTypedSpriteGroup<NoteHoldCover>();
    this.noteHoldCovers.zIndex = 40;
    this.add(this.noteHoldCovers);

    this.noteSplashes = new FlxTypedSpriteGroup<NoteSplash>(0, 0, NOTE_SPLASH_CAP);
    this.noteSplashes.zIndex = 50;
    this.add(this.noteSplashes);

    var backgroundWidth:Float = KEY_COUNT * Strumline.NOTE_SPACING + BACKGROUND_PAD * 2;
    #if mobile
    if (inArrowControlSchemeMode && isPlayer)
    {
      backgroundWidth = backgroundWidth * 1.84;
    }
    #end
    this.background = new FunkinSprite(0, 0).makeSolidColor(Std.int(backgroundWidth), FlxG.height, 0xFF000000);
    // Convert the percent to a number between 0 and 1.
    this.background.alpha = Preferences.strumlineBackgroundOpacity / 100.0;
    this.background.scrollFactor.set(0, 0);
    this.background.x = -BACKGROUND_PAD;
    #if mobile
    if (inArrowControlSchemeMode && isPlayer) this.background.x -= 100;
    #end
    this.add(this.background);

    strumlineScale = new FlxCallbackPoint(strumlineScaleCallback);

    this.refresh();

    this.onNoteIncoming = new FlxTypedSignal<NoteSprite->Void>();
    resetScrollSpeed(scrollSpeed);

    for (i in 0...KEY_COUNT)
    {
      var child:StrumlineNote = new StrumlineNote(noteStyle, isPlayer, DIRECTIONS[i]);
      child.x = getXPos(DIRECTIONS[i]);
      child.x += Strumline.STRUMLINE_SIZE / 2 - child.width / 2;
      child.y = 0;
      noteStyle.applyStrumlineOffsets(child);
      this.strumlineNotes.add(child);
    }

    this.heldKeys = [];
    for (i in 0...KEY_COUNT)
    {
      this.heldKeys[i] = [];
    }

    strumlineScale.set(1, 1);

    // This MUST be true for children to update!
    this.active = true;
  }

  override function set_y(value:Float):Float
  {
    super.set_y(value);

    // Keep the background on the screen.
    if (this.background != null) this.background.y = 0;

    return value;
  }

  override function set_alpha(value:Float):Float
  {
    super.set_alpha(value);

    this.background.alpha = Preferences.strumlineBackgroundOpacity / 100.0 * alpha;

    return value;
  }

  /**
   * Refresh the strumline, sorting its children by z-index.
   */
  public function refresh():Void
  {
    sort(SortUtil.byZIndex, FlxSort.ASCENDING);
  }

  override function get_width():Float
  {
    if (strumlineScale == null) strumlineScale = new FlxCallbackPoint(strumlineScaleCallback);

    return KEY_COUNT * Strumline.NOTE_SPACING * noteSpacingScale * strumlineScale.x;
  }

  override public function update(elapsed:Float):Void
  {
    super.update(elapsed);

    updateNotes();

    #if FEATURE_GHOST_TAPPING
    updateGhostTapTimer(elapsed);
    #end
  }

  #if FEATURE_GHOST_TAPPING
  /**
   * @return `true` if no notes are in range of the strumline and the player can spam without penalty.
   */
  public function mayGhostTap():Bool
  {
    // Any notes in range of the strumline.
    if (getNotesMayHit().length > 0)
    {
      return false;
    }
    // Any hold notes in range of the strumline.
    if (getHoldNotesHitOrMissed().length > 0)
    {
      return false;
    }

    // Note has been hit recently.
    if (ghostTapTimer > 0.0) return false;

    // **yippee**
    return true;
  }
  #end

  /**
   * Return notes that are within `Constants.HIT_WINDOW` ms of the strumline.
   * @return An array of `NoteSprite` objects.
   */
  public function getNotesMayHit():Array<NoteSprite>
  {
    return notes.members.filter(function(note:NoteSprite)
    {
      return note != null && note.alive && !note.hasBeenHit && note.mayHit;
    });
  }

  /**
   * Return hold notes that are within `Constants.HIT_WINDOW` ms of the strumline.
   * @return An array of `SustainTrail` objects.
   */
  public function getHoldNotesHitOrMissed():Array<SustainTrail>
  {
    return holdNotes.members.filter(function(holdNote:SustainTrail)
    {
      return holdNote != null && holdNote.alive && (holdNote.hitNote || holdNote.missedNote);
    });
  }

  /**
   * Get a note sprite corresponding to the given note data.
   * @param target The note data for the note sprite.
   * @return The note sprite.
   */
  public function getNoteSprite(target:SongNoteData):NoteSprite
  {
    if (target == null) return null;

    for (note in notes.members)
    {
      if (note == null) continue;
      if (note.alive) continue;

      if (note.noteData == target) return note;
    }

    return null;
  }

  /**
   * Get a hold note sprite corresponding to the given note data.
   * @param target The note data for the hold note.
   * @return The hold note sprite.
   */
  public function getHoldNoteSprite(target:SongNoteData):SustainTrail
  {
    if (target == null || ((target.length ?? 0.0) <= 0.0)) return null;

    for (holdNote in holdNotes.members)
    {
      if (holdNote == null) continue;
      if (holdNote.alive) continue;

      if (holdNote.noteData == target) return holdNote;
    }

    return null;
  }

  /**
   * Call this when resetting the playstate.
   */
  public function vwooshNotes():Void
  {
    var vwooshTime:Float = 0.5;

    for (note in notes.members)
    {
      if (note == null) continue;
      if (!note.alive) continue;

      notes.remove(note);
      notesVwoosh.add(note);

      var targetY:Float = FlxG.height + note.y;
      if (isDownscroll) targetY = note.y - FlxG.height;
      FlxTween.tween(note, {y: targetY}, vwooshTime, {
        ease: FlxEase.expoIn,
        onComplete: function(twn)
        {
          note.kill();
          notesVwoosh.remove(note, true);
          note.destroy();
        }
      });
    }

    for (holdNote in holdNotes.members)
    {
      if (holdNote == null) continue;
      if (!holdNote.alive) continue;

      holdNotes.remove(holdNote);
      holdNotesVwoosh.add(holdNote);

      var targetY:Float = FlxG.height + holdNote.y;
      if (isDownscroll) targetY = holdNote.y - FlxG.height;
      FlxTween.tween(holdNote, {y: targetY}, vwooshTime, {
        ease: FlxEase.expoIn,
        onComplete: function(twn)
        {
          holdNote.kill();
          holdNotesVwoosh.remove(holdNote, true);
          holdNote.destroy();
        }
      });
    }
  }

  /**
   * Enter mini mode, which displays only small strumline notes
   * @param scale scale of strumline
   */
  public function enterMiniMode(scale:Float = 1):Void
  {
    forEach(function(obj:flixel.FlxObject):Void
    {
      if (obj != strumlineNotes) obj.visible = false;
    });

    this.strumlineScale.set(scale, scale);
  }

  /**
   * Called whenever the `strumlineScale` value is updated.
   * @param Scale The new value.
   */
  function strumlineScaleCallback(scale:FlxPoint):Void
  {
    strumlineNotes.forEach(function(note:StrumlineNote):Void
    {
      var styleScale = noteStyle.getStrumlineScale();
      note.scale.set(styleScale * scale.x, styleScale * scale.y);
    });
    setNoteSpacing(noteSpacingScale);
  }

  /**
   * Set note spacing scale
   * @param multiplier multiply x position
   */
  public function setNoteSpacing(multiplier:Float = 1):Void
  {
    noteSpacingScale = multiplier;

    for (i in 0...KEY_COUNT)
    {
      var direction = Strumline.DIRECTIONS[i];
      var note = getByDirection(direction);
      note.x = getXPos(DIRECTIONS[i]) + this.strumlineNotes.x;
      note.x += Strumline.STRUMLINE_SIZE / 2 - note.width / 2;
      note.y = this.strumlineNotes.y;
      noteStyle.applyStrumlineOffsets(note);
    }
  }

  /**
   * For a note's strumTime, calculate its Y position relative to the strumline.
   * NOTE: Assumes Conductor and PlayState are both initialized.
   * @param strumTime
   * @return Float
   * Reverse of vwooshNotes, we bring the notes IN (by their offsets)
   */
  public function vwooshInNotes():Void
  {
    var vwooshTime:Float = 0.5;

    for (note in notes.members)
    {
      if (note == null) continue;
      if (!note.alive) continue;

      note.yOffset = 200;
      if (isDownscroll)
      {
        note.yOffset = -200;
      }
      FlxTween.tween(note, {yOffset: 0}, vwooshTime, {
        ease: FlxEase.expoOut,
        onComplete: function(twn)
        {
          note.yOffset = 0;
        }
      });
    }

    for (holdNote in holdNotes.members)
    {
      if (holdNote == null) continue;
      if (!holdNote.alive) continue;

      holdNote.yOffset = 200;
      if (isDownscroll)
      {
        holdNote.yOffset = -200;
      }
      FlxTween.tween(holdNote, {yOffset: 0}, vwooshTime, {
        ease: FlxEase.expoOut,
        onComplete: function(twn)
        {
          holdNote.yOffset = 0;
        }
      });
    }
  }

  /**
   * One drained pend note from primitives — the literal-record body of
   * `updateNotes`, shared by format-1 literals and format-2 descriptor
   * expansion (holds, may-hit window, compare/strict, GL-only groups).
   * Returns true when the sprite path materialized the note.
   */
  function drainPendNote(pt:Float, pData:Int, pLen:Float, pStack:Int, pUid:Float):Bool
  {
    // Density bypass: even single notes become aggregate run records —
    // per-note judge records are the flood. Holds lose their length
    // (addRunRaw ignores it) and resolve as ordinary misses; at bypass
    // density nothing is hittable anyway.
    if (denseBypass && raidJudge != null && !raidJudge.compareMode
      && !RaidNoteJudge.STRICT && !customPositionData)
    {
      raidJudge.addRunRaw(pt, pData, pLen, pStack > 0 ? pStack : 1, 1, pUid);
      // Bypass skips judgement sprites, not visuals — keep the GL note
      // so the chart still scrolls to the strumline. Run records never
      // materialize, so the uid can't be kill-tracked.
      if (raidGLNotes != null)
        raidGLNotes.addNoteRaw(pt, pData, null, pUid, false);
      return false;
    }
    // kind is always null for streamed notes (the flat event buffer
    // carries no noteKind yet), so length==0 is the tap-note test.
    if (raidJudge != null && !customPositionData && pLen == 0
      && !raidJudge.compareMode)
    {
      raidJudge.addRaw(pt, pData, pStack, pUid);
      if (raidGLNotes != null && !customPositionData)
        raidGLNotes.addNoteRaw(pt, pData, null, pUid);
      return false;
    }

    var snd:SongNoteData = new SongNoteData(pt, pData, pLen, "");
    snd.stack = pStack > 0 ? pStack : 1;
    snd.raidUid = pUid;

    var noteSprite:Null<NoteSprite> = null;
    if (raidJudge != null && !customPositionData && pLen == 0)
    {
      // compareMode: sprite now, record alongside for verification.
      noteSprite = buildNoteSprite(snd);
      raidJudge.add(snd, noteSprite);
    }
    else
    {
      noteSprite = buildNoteSprite(snd);
      if (noteSprite != null && pLen > 0)
        noteSprite.holdNoteSprite = buildHoldNoteSprite(snd);
    }

    if (noteSprite != null) onNoteIncoming.dispatch(noteSprite);
    if (raidGLNotes != null && !customPositionData)
      raidGLNotes.addNote(snd, noteSprite);
    return true;
  }

  /**
   * Called every frame to update the position and hitbox of each child note.
   */
  public function updateNotes():Void
  {
    // Expand bypassed REPEAT feeds whose repeats just entered the render
    // window. Runs before the early-out below: feeds can outlive the pend
    // queue (the element was consumed atomically), so this must not depend
    // on raidPendingCount().
    #if (cpp && (windows || android))
    if (raidSide >= 0 && raidGLNotes != null && glRepeatFeeds.length > 0)
    {
      var glNow:Float = conductorInUse.songPosition;
      var glHi:Float = glNow + renderDistanceMs;
      // Notes older than this are dead-on-arrival (the GL shader clips
      // them at the same horizon) — skip feeding them entirely.
      var glDead:Float = glNow - raidGLNotes.killGraceMs;
      var fw:Int = 0;
      for (fi in 0...glRepeatFeeds.length)
      {
        var f:RaidGLRepeatFeed = glRepeatFeeds[fi];
        var lastRt:Float = f.dt > 0.0001 ? f.t0 + (f.n - 1) * f.dt : f.t0;
        if (f.nextR < f.n && lastRt > glDead)
        {
          if (f.dt > 0.0001)
          {
            // Repeat times are arithmetic: the in-window range is O(1).
            var rHi:Int = Std.int(Math.floor((glHi - f.t0) / f.dt));
            if (rHi >= f.n) rHi = f.n - 1;
            var rLo:Int = f.nextR;
            var rDead:Int = Std.int(Math.ceil((glDead - f.t0) / f.dt));
            if (rDead > rLo) rLo = rDead;
            if (rLo < 0) rLo = 0;
            // Density quantization: repeats closer than ~2 screen px are
            // indistinguishable stacked quads, so ultra-dense chains emit
            // at a stride instead of flooding times[]/staging. Only
            // affects GL cosmetics — judge records still see every repeat.
            var pxPerMs:Float = Constants.PIXELS_PER_MS
              * (scrollSpeed > 0.01 ? scrollSpeed : 0.01);
            var minDt:Float = pxPerMs > 0.001
              ? Math.min(2.0 / pxPerMs, 200.0) : 200.0;
            var stride:Int = Std.int(Math.ceil(minDt / f.dt));
            if (stride < 1) stride = 1;
            var r:Int = rLo;
            while (r <= rHi)
            {
              var rt:Float = f.t0 + r * f.dt;
              for (g in 0...f.gd.length)
                raidGLNotes.addNoteRaw(rt, f.gd[g], null, -1, false);
              r += stride;
            }
            if (rHi + 1 > f.nextR) f.nextR = rHi + 1;
          }
          else if (f.t0 <= glHi && f.t0 > glDead)
          {
            // Degenerate zero-stride repeat: all R copies share t0.
            for (g in 0...f.gd.length)
              raidGLNotes.addNoteRaw(f.t0, f.gd[g], null, -1, false);
            f.nextR = f.n;
          }
          glRepeatFeeds[fw++] = f;
        }
      }
      while (glRepeatFeeds.length > fw) glRepeatFeeds.pop();
    }
    #end

    // noteData stays empty for engine-streamed charts — their notes live
    // in the engine's native pend queue until drained below. Live sprites
    // (members is a high-water recycle pool) still need per-frame updates,
    // so only skip when literally nothing exists.
    if (noteData.length == 0 && raidPendingCount() == 0
      && notes.members.length == 0 && holdNotes.members.length == 0) return;
    RaidProf.begin("strum");

    // `notes.members` doubles as the sprite recycle pool: killed sprites
    // stay in the array until `getFirstAvailable` revives them, so the
    // array length is a high-water mark that never shrinks on its own.
    // Dense charts (E404C) push it to ~13k, and every per-frame loop —
    // plus the per-beat insertionSort — then pays O(members) forever.
    // Compact dead entries once the array grows past the threshold,
    // keeping a small dead tail as recycle candidates.
    if (notes.members.length > GROUP_COMPACT_THRESHOLD)
      compactSpriteGroup(notes);
    if (holdNotes.members.length > GROUP_COMPACT_THRESHOLD)
      compactSpriteGroup(holdNotes);

    // Ensure note data gets reset if the song happens to loop.
    // NOTE: I had to remove this line because it was causing notes visible during the countdown to be placed multiple times.
    // I don't remember what bug I was trying to fix by adding this.
    // if (conductorInUse.currentStep == 0) nextNoteIndex = 0;

    var songStart:Float = PlayState.instance?.startTimestamp ?? 0.0;
    var hitWindowStart:Float = conductorInUse.songPosition - Constants.HIT_WINDOW_MS;
    var renderWindowStart:Float = conductorInUse.songPosition + renderDistanceMs;

    // Drain the engine's native pend queue through the same
    // render-window gate as noteData below. Judge-eligible notes become
    // RaidNoteJudge records (or raw GL entries) with NO SongNoteData
    // allocation; everything else materializes the object here, at the
    // last moment before it can actually appear on screen. Records are
    // 5 doubles: [timeMs, data, lengthMs, stack, id].
    #if (cpp && (windows || android))
    if (raidSide >= 0)
    {
      RaidProf.begin("sdrain");
      var dbg:Bool = RaidProf.enabled;
      var pendPre:Int = dbg ? RaidEngine.pendCount(raidSide) : 0;
      // Expired-prefix fast path: records the drain would skip one-by-one
      // (t < songStart || t < hitWindowStart) are dropped natively in one
      // pass. The judged band [songStart, hitWindowStart) is reported to
      // the judge as an aggregate miss/auto-hit run — identical tallies
      // to per-note judging, and no longer silently dropped. Strict mode
      // and compareMode keep the per-record reference path.
      if (raidJudge != null && !raidJudge.compareMode && !RaidNoteJudge.STRICT)
      {
        var ex = RaidEngine.pendExpire(raidSide, songStart, hitWindowStart);
        if (ex != null)
        {
          var eJudged:Int = Std.int(ex[0]);
          if (eJudged > 0)
            raidJudge.addExpired(ex[1], eJudged, ex[2], ex[3], ex[5], ex[6]);
          RaidProf.count("sexp", eJudged + Std.int(ex[4]));
        }
      }
      else RaidProf.count("sgate", 1);
      // Element walk (format 1 degenerates to stride-5 literals; format 2
      // adds BLOCK/RUN descriptors — RUN_DESCRIPTOR_ABI.md §5). Literals
      // take the per-note path unchanged; BLOCK groups aggregate into
      // judge run records unless they hold notes, sit in the controlled
      // side's may-hit window, or need per-note identity (compare mode).
      var pendN:Int = RaidEngine.pendElems(raidSide);
      raidQHead = -1;
      raidQTail = -1;
      if (pendN > 0)
      {
        var pp = RaidEngine.pendPtr(raidSide);
        raidQHead = RaidEngine.pendElemTime(pp, 0);
        var pi:Int = 0;
        var off:Int = 0;
        var sdrained:Int = 0;
        var sskipped:Int = 0;
        var smaterialized:Int = 0;
        // Aggregate delivery requires the batch judge — compare mode and
        // STRICT keep per-note records (STRICT pins format 1 anyway).
        // The controlled human side can NEVER aggregate: a run record
        // resolves wholesale at its timestamp, so notes inside the
        // may-hit window would be un-hittable. mayHit sides expand
        // every group per-note (identical to the format-1 path).
        var mayHit:Bool = isPlayer &&
          !(PlayState.instance != null && PlayState.instance.isBotPlayMode);
        var canAgg:Bool = raidJudge != null && !customPositionData &&
          !raidJudge.compareMode && !RaidNoteJudge.STRICT && !mayHit;
        // Density bypass deliberately includes the may-hit side: past
        // DENSE_BYPASS_NPS nothing is hittable, and run records resolve
        // as ordinary miss-runs there (getPendingMayHit skips them).
        var canBypass:Bool = raidJudge != null && !customPositionData &&
          !raidJudge.compareMode && !RaidNoteJudge.STRICT;
        while (pi < pendN)
        {
          var esz:Int = Std.int(RaidEngine.pendElemSize(pp, off));
          if (esz <= 0) break; // corrupt element — leave queued
          if (!denseBypass && denseNotes > DENSE_BYPASS_INSTANT)
            denseBypass = true;
          var et:Float = RaidEngine.pendElemTime(pp, off);
          raidQTail = et;
          var tag:Float = pp[off];
          if (tag == -2.0)
          {
            // RUN: the emitter never produces these today; expand
            // per-note so skip/window gating stays exact. The element is
            // consumed whole — tail notes past the render window land in
            // the judge early (bounded by the logical cap).
            RaidNoteJudge.forEachElementNote(pp, off, esz,
              function(rt, rd, rl, rs, ru) {
                if (rt < songStart || rt < hitWindowStart) { sskipped++; return; }
                if (drainPendNote(rt, rd, rl, rs, ru)) smaterialized++;
              });
            pi++;
            off += esz;
            sdrained++;
            continue;
          }
          // REPEAT is exempt from the atomic skip — its tail repeats
          // may still be in-window even when t0 is past due (expire
          // splits the prefix when active; per-repeat gating below
          // covers the inactive path).
          if (tag != -3.0 && (et < songStart || et < hitWindowStart))
          {
            // Element wholly past due (expire handles this when active;
            // this covers compare/strict drains). BLOCK is atomic.
            var eSkip:Int = tag == -1.0
              ? RaidNoteJudge.elemLogical(pp, off) : 1;
            sskipped += eSkip;
            denseNotes += eSkip;
            pi++;
            off += esz;
            continue;
          }
          if (et > renderWindowStart) break; // too far ahead to render
          denseNotes += RaidNoteJudge.elemLogical(pp, off);
          if (tag >= 0.0)
          {
            if (drainPendNote(et, Std.int(pp[off + 1]), pp[off + 2],
              Std.int(pp[off + 3]), pp[off + 4])) smaterialized++;
            pi++;
            off += 5;
            sdrained++;
            continue;
          }
          if (tag == -3.0)
          {
            // REPEAT: R identical BLOCK bodies at stride dt; repeat r
            // sits at t0 + r*dt with every uid shifted by r*uStep. The
            // element is atomic — all repeats are delivered now even
            // when the tail is past the render window (bounded by the
            // logical cap; auto-side run records resolve at their own
            // timestamps, controlled-side records materialize on time).
            var rt0:Float = pp[off + 1];
            var rdt:Float = pp[off + 2];
            var rN:Int = Std.int(pp[off + 3]);
            var rUS:Float = pp[off + 4];
            var rG:Int = Std.int(pp[off + 5]);
            var rLogical:Int = Std.int(
              RaidNoteJudge.elemLogical(pp, off) / rN);
            var rgc:Int = off + 6;
            // GL feed snapshot: the element is consumed atomically, so
            // repeats past the render window can't be expanded now —
            // glRepeatFeeds re-expands them per-frame as the window
            // reaches them. Group `data` ints are repeat-invariant
            // (only uids shift), so one small record covers all R.
            // Covers every aggregated group: all groups under density
            // bypass, tap groups only under canAgg (hold groups keep
            // per-note sprites). May-hit non-bypass sides never
            // aggregate, so they never reach this path.
            if (canBypass && raidGLNotes != null && (denseBypass || !mayHit))
            {
              var gf = new RaidGLRepeatFeed();
              gf.t0 = rt0;
              gf.dt = rdt;
              gf.n = rN;
              gf.gd = [];
              var gcw:Int = rgc;
              for (g in 0...rG)
              {
                if (denseBypass || pp[gcw + 1] == 0)
                  gf.gd.push(Std.int(pp[gcw]));
                gcw = RaidNoteJudge.groupEnd(pp, gcw);
              }
              if (gf.gd.length > 0)
              {
                gf.nextR = 0;
                glRepeatFeeds.push(gf);
              }
            }
            for (r in 0...rN)
            {
              var rt:Float = rt0 + r * rdt;
              if (rt < songStart || rt < hitWindowStart)
              {
                sskipped += rLogical;
                continue;
              }
              var ub:Float = r * rUS;
              var gc:Int = rgc;
              for (g in 0...rG)
              {
                var gEnd:Int = RaidNoteJudge.groupEnd(pp, gc);
                var gLen:Float = pp[gc + 1];
                var gN:Int = Std.int(pp[gc + 2]);
                if (denseBypass && canBypass)
                {
                  // Density bypass: one aggregate run record per group,
                  // no per-note records — holds included. GL notes come
                  // from the windowed feed snapshots instead of per-note
                  // expansion (all repeats would flood times[] upfront).
                  raidJudge.addRunRaw(rt, Std.int(pp[gc]), gLen,
                    RaidNoteJudge.blockStackSum(pp, gc), gN,
                    RaidNoteJudge.groupUid0(pp, gc) + ub);
                }
                else if (raidJudge != null && canAgg && gLen == 0)
                {
                  // Tap-note group: one aggregate judge record per
                  // (repeat, group). GL notes come from the windowed
                  // glRepeatFeeds snapshot — expanding every repeat
                  // here would flood times[] with the whole chain.
                  raidJudge.addRunRaw(rt, Std.int(pp[gc]), gLen,
                    RaidNoteJudge.blockStackSum(pp, gc), gN,
                    RaidNoteJudge.groupUid0(pp, gc) + ub);
                }
                else
                {
                  RaidNoteJudge.forEachGroupNote(pp, gc, gEnd, rt,
                    function(nt, nd, nl, ns, nu) {
                      if (drainPendNote(nt, nd, nl, ns, nu)) smaterialized++;
                    }, ub);
                }
                gc = gEnd;
              }
            }
            pi++;
            off += esz;
            sdrained++;
            continue;
          }
          // BLOCK descriptor: per-group aggregate vs per-note expansion.
          var gcount:Int = Std.int(pp[off + 2]);
          var gc:Int = off + 3;
          for (g in 0...gcount)
          {
            var gEnd:Int = RaidNoteJudge.groupEnd(pp, gc);
            var gLen:Float = pp[gc + 1];
            var gN:Int = Std.int(pp[gc + 2]);
            if (denseBypass && canBypass)
            {
              // Density bypass: one aggregate run record per group,
              // no per-note records — holds included. GL gets one quad
              // per group: every note in a group shares (t, data), so
              // per-note expansion would draw identical overlapping
              // sprites anyway.
              raidJudge.addRunRaw(et, Std.int(pp[gc]), gLen,
                RaidNoteJudge.blockStackSum(pp, gc), gN,
                RaidNoteJudge.groupUid0(pp, gc));
              if (raidGLNotes != null)
                raidGLNotes.addNoteRaw(et, Std.int(pp[gc]), null, -1, false);
            }
            else if (raidJudge != null && canAgg && gLen == 0)
            {
              // Tap-note group outside the may-hit window: one aggregate
              // judge record; GL notes still need per-note expansion.
              raidJudge.addRunRaw(et, Std.int(pp[gc]), gLen,
                RaidNoteJudge.blockStackSum(pp, gc), gN,
                RaidNoteJudge.groupUid0(pp, gc));
              if (raidGLNotes != null && !customPositionData)
              {
                var gl = raidGLNotes;
                RaidNoteJudge.forEachGroupNote(pp, gc, gEnd, et,
                  function(gt, gd, gl2, gs, gu) {
                    gl.addNoteRaw(gt, gd, null, gu, false);
                  });
              }
            }
            else
            {
              RaidNoteJudge.forEachGroupNote(pp, gc, gEnd, et,
                function(nt, nd, nl, ns, nu) {
                  if (drainPendNote(nt, nd, nl, ns, nu)) smaterialized++;
                });
            }
            gc = gEnd;
          }
          pi++;
          off += esz;
          sdrained++;
        }
        // Consume exactly the drained prefix — elements past the render
        // window break stay queued for a later frame.
        if (pi > 0) RaidEngine.pendConsumeElems(raidSide, pi);
        RaidProf.count("sdn", sdrained);
        RaidProf.count("ssk", sskipped);
        RaidProf.count("smat", smaterialized);
        if (dbg)
        {
          RaidProf.count("spre", pendPre);
          RaidProf.count("smid", pendN);
          RaidProf.count("sres", pendN - pi);
          RaidProf.count("sf", 1);
          RaidProf.count(pi < pendN ? "sbrk" : "sall");
          RaidProf.count("srd", Std.int(renderDistanceMs));
        }
        RaidProf.end("sdrain");
        }
      // Density circuit-breaker evaluation: notes delivered per song-
      // second over the last ~500 ms of song time. Hysteresis keeps it
      // from flickering; it also runs when the pend is empty so a dense
      // section that just ended releases the bypass.
      var posNow:Float = conductorInUse.songPosition;
      if (densePrevPos >= 0 && posNow > densePrevPos)
      {
        denseSpan += posNow - densePrevPos;
        if (denseSpan >= 500)
        {
          var rate:Float = denseNotes / denseSpan * 1000;
          if (!denseBypass && rate > DENSE_BYPASS_NPS) denseBypass = true;
          else if (denseBypass && rate < DENSE_BYPASS_EXIT) denseBypass = false;
          denseNotes = 0;
          denseSpan = 0;
        }
      }
      densePrevPos = posNow;
      // While the circuit-breaker is engaged the judge merges all due
      // records per direction per tick — per-run script/sound costs
      // would otherwise dominate the frame at >2048 notes/sec.
      if (raidJudge != null) raidJudge.mergeBypass = denseBypass;
    }
    #end

    for (noteIndex in nextNoteIndex...noteData.length)
    {
      var note:Null<SongNoteData> = noteData[noteIndex];
      if (note == null) continue; // Note is blank
      if (note.time < songStart || note.time < hitWindowStart)
      {
        // Note is in the past, skip it.
        nextNoteIndex = noteIndex + 1;
        continue;
      }
      if (note.time > renderWindowStart) break; // Note is too far ahead to render

      // trace("Strumline: Rendering note at index " + noteIndex + " with strum time " + note.time);

      // RAID judgement engine: standard tap notes are tracked as data
      // records and only materialize a NoteSprite at judgement time.
      // Holds, kinded notes and custom-position charts keep the sprite path.
      var noteSprite:Null<NoteSprite> = null;
      if (raidJudge != null && !customPositionData
        && note.length == 0 && note.kind == null)
      {
        if (raidJudge.compareMode)
        {
          // Comparison mode: build the sprite normally AND track the record.
          noteSprite = buildNoteSprite(note);
          raidJudge.add(note, noteSprite);
        }
        else
        {
          raidJudge.add(note);
        }
      }
      else
      {
        noteSprite = buildNoteSprite(note);

        if (noteSprite != null && note.length > 0)
        {
          noteSprite.holdNoteSprite = buildHoldNoteSprite(note);
        }
      }

      nextNoteIndex = noteIndex + 1; // Increment the nextNoteIndex rather than splicing the array, because splicing is slow.

      if (noteSprite != null) onNoteIncoming.dispatch(noteSprite);

      if (raidGLNotes != null && !customPositionData)
        raidGLNotes.addNote(note, noteSprite);
    }

    // Update rendering of notes.
    for (note in notes.members)
    {
      if (note == null || !note.alive) continue;
      // Set the note's position.
      if (!customPositionData) note.y = this.y
        - INITIAL_OFFSET
        + GRhythmUtil.getNoteY(note.strumTime, scrollSpeed, isDownscroll, conductorInUse)
        + note.yOffset;

      // If the note is miss
      var isOffscreen:Bool = isDownscroll ? note.y > FlxG.height : note.y < -note.height;
      if (note.handledMiss && isOffscreen)
      {
        killNote(note);
      }
    }

    // Update rendering of hold notes.
    for (holdNote in holdNotes.members)
    {
      if (holdNote == null || !holdNote.alive) continue;

      if (conductorInUse.songPosition > holdNote.strumTime && holdNote.hitNote && !holdNote.missedNote)
      {
        if (isPlayer && !isKeyHeld(holdNote.noteDirection))
        {
          // Stopped pressing the hold note.
          playStatic(holdNote.noteDirection);
          holdNote.missedNote = true;
          holdNote.visible = true;
          holdNote.alpha = 0.0; // Completely hide the dropped hold note.
        }
      }

      final magicNumberIGuess:Float = 8;
      var renderWindowEnd:Float = holdNote.strumTime + holdNote.fullSustainLength + Constants.HIT_WINDOW_MS + (renderDistanceMs / magicNumberIGuess);

      if (holdNote.missedNote && conductorInUse.songPosition >= renderWindowEnd)
      {
        // Hold note is offscreen, kill it.
        holdNote.visible = false;
        holdNote.kill(); // Do not destroy! Recycling is faster.
      }
      else if (holdNote.hitNote && holdNote.sustainLength <= 0)
      {
        if (isPlayer)
        {
          // Hold note's final vibration.
          noteVibrations.tryHoldNoteVibration(true);
        }

        // Hold note is completed, kill it.
        if (isKeyHeld(holdNote.noteDirection))
        {
          playPress(holdNote.noteDirection);
        }
        else
        {
          playStatic(holdNote.noteDirection);
        }

        if (holdNote.cover != null && isPlayer)
        {
          holdNote.cover.playEnd();
        }
        else if (holdNote.cover != null)
        {
          // *lightning* *zap* *crackle*
          holdNote.cover.visible = false;
          holdNote.cover.kill();
        }

        holdNote.visible = false;
        holdNote.kill();
      }
      else if (holdNote.missedNote && (holdNote.fullSustainLength > holdNote.sustainLength))
      {
        // Hold note was dropped before completing, keep it in its clipped state.
        holdNote.visible = true;

        var yOffset:Float = (holdNote.fullSustainLength - holdNote.sustainLength) * Constants.PIXELS_PER_MS;

        if (!customPositionData)
        {
          if (isDownscroll)
          {
            holdNote.y = this.y
              - INITIAL_OFFSET
              + GRhythmUtil.getNoteY(holdNote.strumTime, scrollSpeed, isDownscroll, conductorInUse)
              - holdNote.height
              + STRUMLINE_SIZE / 2
              + holdNote.yOffset;
          }
          else
          {
            holdNote.y = this.y
              - INITIAL_OFFSET
              + GRhythmUtil.getNoteY(holdNote.strumTime, scrollSpeed, isDownscroll, conductorInUse)
              + yOffset
              + STRUMLINE_SIZE / 2
              + holdNote.yOffset;
          }
        }

        // Clean up the cover.
        if (holdNote.cover != null)
        {
          holdNote.cover.visible = false;
          holdNote.cover.kill();
        }
      }
      else if (conductorInUse.songPosition > holdNote.strumTime && holdNote.hitNote)
      {
        // Hold note is currently being hit, clip it off.
        holdConfirm(holdNote.noteDirection);
        holdNote.visible = true;

        holdNote.sustainLength = (holdNote.strumTime + holdNote.fullSustainLength) - conductorInUse.songPosition;

        if (holdNote.sustainLength <= 10)
        {
          holdNote.visible = false;
        }

        if (!customPositionData)
        {
          if (isDownscroll)
          {
            holdNote.y = this.y - INITIAL_OFFSET - holdNote.height + STRUMLINE_SIZE / 2;
          }
          else
          {
            holdNote.y = this.y - INITIAL_OFFSET + STRUMLINE_SIZE / 2;
          }
        }
      }
      else
      {
        // Hold note is new, render it normally.
        holdNote.visible = true;

        if (!customPositionData)
        {
          if (isDownscroll)
          {
            holdNote.y = this.y
              - INITIAL_OFFSET
              + GRhythmUtil.getNoteY(holdNote.strumTime, scrollSpeed, isDownscroll, conductorInUse)
              - holdNote.height
              + STRUMLINE_SIZE / 2
              + holdNote.yOffset;
          }
          else
          {
            holdNote.y = this.y
              - INITIAL_OFFSET
              + GRhythmUtil.getNoteY(holdNote.strumTime, scrollSpeed, isDownscroll, conductorInUse)
              + STRUMLINE_SIZE / 2
              + holdNote.yOffset;
          }
        }
      }
    } // Update rendering of pressed keys.

    for (dir in DIRECTIONS)
    {
      if (isKeyHeld(dir) && getByDirection(dir).getCurrentAnimation() == 'static')
      {
        playPress(dir);
      }

      // Added this to prevent sustained vibrations not ending issue.
      if (!isKeyHeld(dir) && isPlayer) noteVibrations.noteStatuses[dir] = NoteStatus.idle;
    }
    RaidProf.end("strum");
  }

  /**
   * Return notes that are within, or way after, `Constants.HIT_WINDOW` ms of the strumline.
   * @return An array of `NoteSprite` objects.
   */
  public function getNotesOnScreen():Array<NoteSprite>
  {
    return notes.members.filter(function(note:NoteSprite)
    {
      return note != null && note.alive && !note.hasBeenHit;
    });
  }

  #if FEATURE_GHOST_TAPPING
  function updateGhostTapTimer(elapsed:Float):Void
  {
    // If it's still our turn, don't update the ghost tap timer.
    if (getNotesOnScreen().length > 0) return;

    ghostTapTimer -= elapsed;

    if (ghostTapTimer <= 0)
    {
      ghostTapTimer = 0;
    }
  }
  #end

  /**
   * Called when the PlayState skips a large amount of time forward or backward.
   */
  public function handleSkippedNotes():Void
  {
    // By calling clean(), we remove all existing notes so they can be re-added.
    clean();
    raidGLNotes?.reset();
    raidJudge?.reset();
    clearRaidPending();
    // By setting noteIndex to 0, the next update will skip past all the notes that are in the past.
    nextNoteIndex = 0;
  }

  /**
   * Called on each beat of the song.
   */
  public function onBeatHit():Void
  {
    // why are we doing this every beat? >:(
    if (notes.members.length > 1) notes.members.insertionSort(compareNoteSprites.bind(FlxSort.ASCENDING));

    if (holdNotes.members.length > 1) holdNotes.members.insertionSort(compareHoldNoteSprites.bind(FlxSort.ASCENDING));
  }

  /**
   * Called when a key is pressed.
   * @param dir The direction of the key that was pressed.
   * @param keyCode The key input used to press the direction. Used to distinguish when two keys for the same direction are pressed.
   */
  public function pressKey(dir:NoteDirection, keyCode:Int):Void
  {
    heldKeys[dir].push(keyCode);
  }

  /**
   * Called when a key is released.
   * @param dir The direction of the key that was released.
   * @param keyCode The key input used to press the direction. Used to distinguish when two keys for the same direction are pressed.
   *   If null, all keys for the direction are released.
   */
  public function releaseKey(dir:NoteDirection, ?keyCode:Int):Void
  {
    if (keyCode == null)
    {
      heldKeys[dir].clear();
    }
    else
    {
      heldKeys[dir].remove(keyCode);
    }
  }

  /**
   * Check if a key is held down.
   * @param dir The direction of the key to check.
   * @return `true` if the key is held down, `false` otherwise.
   */
  public function isKeyHeld(dir:NoteDirection):Bool
  {
    return heldKeys[dir].length > 0;
  }

  /**
   * Called when the song is reset.
   * Removes any special animations and the like.
   * Doesn't reset the notes from the chart, that's handled by the PlayState.
   */
  public function clean():Void
  {
    for (note in notes.members)
    {
      if (note == null) continue;
      killNote(note);
    }

    for (holdNote in holdNotes.members)
    {
      if (holdNote == null) continue;
      holdNote.kill();
    }

    for (splash in noteSplashes)
    {
      if (splash == null) continue;
      splash.kill();
    }

    for (cover in noteHoldCovers)
    {
      if (cover == null) continue;
      cover.kill();
    }

    heldKeys = [[], [], [], []];

    for (dir in DIRECTIONS)
    {
      playStatic(dir);
    }
    resetScrollSpeed();

    #if FEATURE_GHOST_TAPPING
    ghostTapTimer = 0;
    #end
  }

  /**
   * Apply note data from a chart to this strumline.
   * Note data should be valid and apply only to this strumline.
   * @param data The note data to apply.
   */
  public function applyNoteData(data:Array<SongNoteData>):Void
  {
    this.notes.clear();

    this.noteData = data.copy();
    this.nextNoteIndex = 0;
    raidGLNotes?.reset();
    raidJudge?.reset();
    clearRaidPending();

    // Sort the notes by strumtime.
    this.noteData.insertionSort(compareNoteData.bind(FlxSort.ASCENDING));
  }

  /**
   * Add a note data to the strumline.
   * This will not remove existing notes, so you should call `applyNoteData` if you want to reset the strumline.
   * @param note The note data to add.
   * @param sort Whether to sort the note data after adding.
   */
  public function addNoteData(note:SongNoteData, sort:Bool = true):Void
  {
    if (note == null) return;

    this.noteData.push(note);
    if (sort) this.noteData.sort(compareNoteData.bind(FlxSort.ASCENDING));
  }

  /** Unconsumed pending entries in the engine's native pend queue. */
  public function raidPendingCount():Int
  {
    #if (cpp && (windows || android))
    return raidSide >= 0 ? RaidEngine.pendCount(raidSide) : 0;
    #else
    return 0;
    #end
  }

  /** Drop all queued streamed notes (seek/reset). */
  public function clearRaidPending():Void
  {
    #if (cpp && (windows || android))
    if (raidSide >= 0) RaidEngine.pendClear();
    denseBypass = false;
    denseNotes = 0;
    denseSpan = 0;
    densePrevPos = -1;
    glRepeatFeeds = [];
    if (raidJudge != null) raidJudge.mergeBypass = false;
    #end
  }

  /**
   * Hit a note.
   * @param note The note to hit.
   * @param removeNote True to remove the note immediately, false to make it transparent and let it move offscreen.
   */
  public function hitNote(note:NoteSprite, removeNote:Bool = true):Void
  {
    playConfirm(note.direction);
    note.hasBeenHit = true;

    var playState = PlayState.instance;
    if (playState != null)
    {
      // NOTE: `isPlayer` means "human-controlled" (false in botplay), not "player side".
      // Compare against the actual strumline reference instead.
      // Stacked notes count every note they stand for.
      final stack:Int = note.noteData?.stack ?? 1;
      if (playState.playerStrumline == this) playState.playerNotesHit += stack;
      else playState.opponentNotesHit += stack;
    }

    if (removeNote)
    {
      killNote(note);
    }
    else
    {
      note.alpha = 0.5;
      note.desaturate();
      // GL notes have no desaturated-dim equivalent and sprites are
      // hidden while the GL path is active — the note was judged, so
      // its GL copy dies on any hit, not just removeNote ones.
      if (note.noteData != null) raidGLNotes?.noteKilled(note.noteData);
    }

    if (note.holdNoteSprite != null)
    {
      note.holdNoteSprite.hitNote = true;
      note.holdNoteSprite.missedNote = false;

      note.holdNoteSprite.sustainLength = Math.min(note.holdNoteSprite.fullSustainLength,
        (note.holdNoteSprite.strumTime + note.holdNoteSprite.fullSustainLength) - conductorInUse.songPosition);
    }

    #if FEATURE_GHOST_TAPPING
    ghostTapTimer = Constants.GHOST_TAP_DELAY;
    #end
  }

  /**
   * Rebuild a sprite group's member array in place, keeping every live
   * member plus up to `GROUP_DEAD_KEEP` dead ones (recycle candidates for
   * `getFirstAvailable`). Operates on the live `members` array — FlxGroup
   * exposes it by reference — so `members.length` shrinks immediately.
   * Member order is preserved; dead entries are kept in place so alive
   * ordering (and thus render order) is untouched.
   */
  static function compactSpriteGroup<T:flixel.FlxSprite>(group:FlxTypedSpriteGroup<T>):Void
  {
    var m:Array<T> = group.members;
    var w:Int = 0;
    var deadKept:Int = 0;
    for (i in 0...m.length)
    {
      var b:T = m[i];
      if (b == null) continue;
      if (b.exists)
      {
        m[w] = b;
        w++;
      }
      else if (deadKept < GROUP_DEAD_KEEP)
      {
        m[w] = b;
        w++;
        deadKept++;
      }
    }
    m.resize(w);
    RaidProf.count("compact");
  }

  /**
   * Kill a note heading towards the strumline.
   * @param note The note to kill. Gets recycled and reused for performance.
   */
  public function killNote(note:NoteSprite):Void
  {
    if (note == null) return;
    note.visible = false;
    note.kill();
    raidGLNotes?.noteKilled(note.noteData);

    if (note.holdNoteSprite != null)
    {
      note.holdNoteSprite.missedNote = true;
      note.holdNoteSprite.visible = false;
    }
  }

  /**
   * Get a strumline note sprite by its index.
   * @param index The index of the note to get.
   * @return The note.
   */
  public function getByIndex(index:Int):StrumlineNote
  {
    return this.strumlineNotes.members[index];
  }

  /**
   * Get a strumline note sprite by its direction.
   * @param direction The direction of the note to get.
   * @return The note.
   */
  public function getByDirection(direction:NoteDirection):StrumlineNote
  {
    return getByIndex(DIRECTIONS.indexOf(direction));
  }

  /**
   * Play a static animation for a given direction.
   * @param direction The direction of the note to play the static animation for.
   */
  public function playStatic(direction:NoteDirection):Void
  {
    getByDirection(direction).playStatic();

    if (isPlayer) noteVibrations.noteStatuses[direction] = NoteStatus.idle;
  }

  /**
   * Play a press animation for a given direction.
   * @param direction The direction of the note to play the press animation for.
   */
  public function playPress(direction:NoteDirection):Void
  {
    getByDirection(direction).playPress();

    if (isPlayer) noteVibrations.noteStatuses[direction] = NoteStatus.pressed;
  }

  /**
   * Play a confirm animation for a given direction.
   * @param direction The direction of the note to play the confirm animation for.
   */
  public function playConfirm(direction:NoteDirection):Void
  {
    getByDirection(direction).playConfirm();

    if (isPlayer) noteVibrations.noteStatuses[direction] = NoteStatus.confirm;
  }

  /**
   * Play a confirm animation for a hold note.
   * @param direction The direction of the note to play the confirm animation for.
   */
  public function holdConfirm(direction:NoteDirection):Void
  {
    getByDirection(direction).holdConfirm();

    if (isPlayer) noteVibrations.noteStatuses[direction] = NoteStatus.holdConfirm;
  }

  /**
   * Check if a given direction is playing the confirm animation.
   * @param direction The direction of the note to check.
   * @return `true` if the note is playing the confirm animation, `false` otherwise.
   */
  public function isConfirm(direction:NoteDirection):Bool
  {
    return getByDirection(direction).isConfirm();
  }

  /**
   * Play a note splash for a given direction.
   * @param direction The direction of the note to play the splash animation for.
   */
  public function playNoteSplash(direction:NoteDirection):Void
  {
    if (!showNotesplash) return;
    if (!noteStyle.isNoteSplashEnabled()) return;

    var splash:NoteSplash = this.constructNoteSplash();

    if (splash != null)
    {
      splash.play(direction);

      splash.x = this.x;
      splash.x += getXPos(direction);
      splash.x += INITIAL_OFFSET;
      splash.x += noteStyle.getSplashOffsets()[0] * splash.scale.x;

      splash.y = this.y;
      splash.y -= INITIAL_OFFSET;
      splash.y += noteStyle.getSplashOffsets()[1] * splash.scale.y;

      splash.graphic.destroyOnNoUse = false;
    }
  }

  /**
   * Play a note hold cover for a given hold note.
   * @param holdNote The hold note to play the cover animation for.
   */
  public function playNoteHoldCover(holdNote:SustainTrail):Void
  {
    if (!showNotesplash) return;
    if (!noteStyle.isHoldNoteCoverEnabled()) return;

    var cover:NoteHoldCover = this.constructNoteHoldCover();

    if (cover != null)
    {
      cover.holdNote = holdNote;
      holdNote.cover = cover;
      cover.visible = true;

      cover.playStart();

      cover.x = this.x;
      cover.x += getXPos(holdNote.noteDirection);
      cover.x += STRUMLINE_SIZE / 2;
      cover.x -= cover.width / 2;
      cover.x += noteStyle.getHoldCoverOffsets()[0] * cover.scale.x;
      cover.x += -12; // hardcoded adjustment, because we are evil.

      cover.y = this.y;
      cover.y += INITIAL_OFFSET;
      cover.y += STRUMLINE_SIZE / 2;
      cover.y += noteStyle.getHoldCoverOffsets()[1] * cover.scale.y;
      cover.y += -96; // hardcoded adjustment, because we are evil.
    }
  }

  /**
   * Build a note sprite for a given note data.
   * @param note The note data to build the note sprite for.
   * @return The note sprite. Will recycle a note sprite from the pool if available for performance.
   */
  public function buildNoteSprite(note:SongNoteData):NoteSprite
  {
    var noteSprite:NoteSprite = constructNoteSprite();

    if (noteSprite != null)
    {
      var noteKind:NoteKind = NoteKindManager.getNoteKind(note.kind);
      var noteKindStyle:NoteStyle = NoteKindManager.getNoteStyle(note.kind, this.noteStyle.id);
      if (noteKindStyle == null) noteKindStyle = NoteKindManager.getNoteStyle(note.kind, null);
      if (noteKindStyle == null) noteKindStyle = this.noteStyle;

      noteSprite.setupNoteGraphic(noteKindStyle);

      var trueScale = new FlxPoint(strumlineScale.x, strumlineScale.y);
      #if mobile
      if (inArrowControlSchemeMode)
      {
        final amplification:Float = (FlxG.width / FlxG.height) / (FlxG.initialWidth / FlxG.initialHeight);
        trueScale.set(strumlineScale.x - ((FlxG.height / FlxG.width) * 0.2) * amplification,
          strumlineScale.y - ((FlxG.height / FlxG.width) * 0.2) * amplification);
      }
      #end

      noteSprite.scale.scale(trueScale.x, trueScale.y);
      noteSprite.updateHitbox();

      noteSprite.direction = note.getDirection();
      noteSprite.noteData = note;

      // Apply per-direction note offsets (falls back to the global note offset).
      // These are art nudges added on top of the sprite's natural centering
      // offset — `updateHitbox()` sets `offset` to `(frameWidth - width) / 2`
      // which is what keeps scaled notes aligned with strumline receptors
      // (which get the same value via `centerOffsets()`). Overwriting it here
      // shifted every falling note ~23px right of its receptor on 0.7-scaled
      // skins. Additive keeps both conventions intact.
      var noteDir:NoteDirection = DIRECTIONS[note.getDirection() % KEY_COUNT];
      var noteOffsets:Array<Float> = noteKindStyle.getNoteOffsetsForDirection(noteDir);
      noteSprite.offset.x += noteOffsets[0];
      noteSprite.offset.y += noteOffsets[1];

      noteSprite.x = this.x;
      noteSprite.x += getXPos(DIRECTIONS[note.getDirection() % KEY_COUNT]);
      noteSprite.x += Strumline.STRUMLINE_SIZE / 2 - noteSprite.width / 2;
      noteSprite.y = -9999;

      noteSprite.graphic.destroyOnNoUse = false;

      if (noteKind != null) noteSprite.scoreable = noteKind.scoreable;
    }

    return noteSprite;
  }

  /**
   * Build a standalone (non-pooled, non-registered) NoteSprite for a
   * direction, used by `RaidGLNotes` to capture per-direction render
   * constants when no real note sprite exists yet (judge-eligible taps
   * never spawn sprites until judgement time).
   * @param dir Direction index (0-3).
   * @return A configured NoteSprite; caller owns it (never added to a group).
   */
  public function buildDirProbeSprite(dir:Int):NoteSprite
  {
    var d:Int = dir % KEY_COUNT;
    var noteDir:NoteDirection = DIRECTIONS[d];
    var s:NoteSprite = new NoteSprite(noteStyle, noteDir);

    var trueScale = new FlxPoint(strumlineScale.x, strumlineScale.y);
    s.scale.scale(trueScale.x, trueScale.y);
    s.updateHitbox();

    var noteOffsets:Array<Float> = noteStyle.getNoteOffsetsForDirection(noteDir);
    s.offset.x += noteOffsets[0];
    s.offset.y += noteOffsets[1];

    s.x = this.x;
    s.x += getXPos(noteDir);
    s.x += Strumline.STRUMLINE_SIZE / 2 - s.width / 2;
    s.y = -9999;
    s.graphic.destroyOnNoUse = false;

    // The constructor's `direction` assignment early-returns while
    // `frames == null`, so the scroll animation was never started and
    // `sprite.frame` is still atlas frame 0 (the down arrow). Re-assign
    // now that frames/animations exist so `frame` syncs to this
    // direction's first animation frame.
    s.direction = d;
    s.update(0);
    return s;
  }

  /**
   * Build a hold note sprite for a given note data.
   * @param note The note data to build the hold note sprite for.
   * @return The hold note sprite. Will recycle a hold note sprite from the pool if available for performance.
   */
  public function buildHoldNoteSprite(note:SongNoteData):SustainTrail
  {
    var holdNoteSprite:SustainTrail = constructHoldNoteSprite();

    if (holdNoteSprite != null)
    {
      var noteKind:NoteKind = NoteKindManager.getNoteKind(note.kind);
      var noteKindStyle:NoteStyle = NoteKindManager.getNoteStyle(note.kind, this.noteStyle.id);
      if (noteKindStyle == null) noteKindStyle = NoteKindManager.getNoteStyle(note.kind, null);
      if (noteKindStyle == null) noteKindStyle = this.noteStyle;

      holdNoteSprite.setupHoldNoteGraphic(noteKindStyle);

      holdNoteSprite.parentStrumline = this;
      holdNoteSprite.noteData = note;
      holdNoteSprite.strumTime = note.time;
      holdNoteSprite.noteDirection = note.getDirection();
      holdNoteSprite.fullSustainLength = note.length;
      holdNoteSprite.sustainLength = note.length;
      holdNoteSprite.missedNote = false;
      holdNoteSprite.hitNote = false;
      holdNoteSprite.visible = true;
      holdNoteSprite.alpha = 1.0;

      holdNoteSprite.x = this.x;
      holdNoteSprite.x += getXPos(DIRECTIONS[note.getDirection() % KEY_COUNT]);
      holdNoteSprite.x += STRUMLINE_SIZE / 2;
      holdNoteSprite.x -= holdNoteSprite.width / 2;
      holdNoteSprite.y = -9999;

      holdNoteSprite.graphic.destroyOnNoUse = false;

      if (noteKind != null) holdNoteSprite.scoreable = noteKind.scoreable;
    }

    return holdNoteSprite;
  }

  /**
   * Custom recycling behavior for note splashes.
   */
  function constructNoteSplash():NoteSplash
  {
    var result:NoteSplash = null;

    // If we haven't filled the pool yet...
    if (noteSplashes.length < noteSplashes.maxSize)
    {
      // Create a new note splash.
      result = new NoteSplash(noteStyle);
      this.noteSplashes.add(result);
    }
    else
    {
      // Else, find a note splash which is inactive so we can revive it.
      result = this.noteSplashes.getFirstAvailable();

      if (result != null)
      {
        result.revive();
      }
      else
      {
        // The note splash pool is full and all note splashes are active,
        // so we just pick one at random to destroy and restart.
        result = FlxG.random.getObject(this.noteSplashes.members);
      }
    }

    return result;
  }

  /**
   * Custom recycling behavior for note hold covers.
   */
  function constructNoteHoldCover():NoteHoldCover
  {
    var result:NoteHoldCover = this.noteHoldCovers.getFirstAvailable();

    if (result != null)
    {
      result.revive();
    }
    else
    {
      // The note hold cover pool is full and all note hold covers are active,
      // We have to create a new note hold cover.
      result = new NoteHoldCover(noteStyle);
      this.noteHoldCovers.add(result);
    }

    return result;
  }

  /**
   * Custom recycling behavior for note sprites.
   */
  function constructNoteSprite():NoteSprite
  {
    var result:NoteSprite = null;

    // Else, find a note which is inactive so we can revive it.
    result = this.notes.getFirstAvailable();

    if (result != null)
    {
      // Revive and reuse the note.
      result.revive();
    }
    else
    {
      // The note sprite pool is full and all note splashes are active.
      // We have to create a new note.
      result = new NoteSprite(noteStyle);
      this.notes.add(result);
    }

    return result;
  }

  /**
   * Custom recycling behavior for hold note sprites.
   */
  function constructHoldNoteSprite():SustainTrail
  {
    var result:SustainTrail = null;

    // Else, find a note which is inactive so we can revive it.
    result = this.holdNotes.getFirstAvailable();

    if (result != null)
    {
      // Revive and reuse the note.
      result.revive();
    }
    else
    {
      // The note sprite pool is full and all note splashes are active.
      // We have to create a new note.
      result = new SustainTrail(0, 0, noteStyle);
      this.holdNotes.add(result);
    }

    return result;
  }

  function getXPos(direction:NoteDirection):Float
  {
    var pos:Float = 0;
    #if mobile
    if (inArrowControlSchemeMode && isPlayer) pos = 35 * (FlxG.width / FlxG.height) / (FlxG.initialWidth / FlxG.initialHeight);
    #end
    return switch (direction)
    {
      case NoteDirection.LEFT:
        -pos * 2;
      case NoteDirection.DOWN:
        -(pos * 2) + (1 * Strumline.NOTE_SPACING) * (noteSpacingScale * strumlineScale.x);
      case NoteDirection.UP:
        pos + (2 * Strumline.NOTE_SPACING) * (noteSpacingScale * strumlineScale.x);
      case NoteDirection.RIGHT:
        pos + (3 * Strumline.NOTE_SPACING) * (noteSpacingScale * strumlineScale.x);
      default:
        -pos * 2;
    }
  }

  /**
   * Apply a small animation which moves the arrow down and fades it in.
   * Only plays at the start of Free Play songs.
   *
   * Note that modifying the offset of the whole strumline won't have the
   * @param arrow The arrow to animate.
   * @param index The index of the arrow in the strumline.
   */
  function fadeInArrow(index:Int, arrow:StrumlineNote):Void
  {
    arrow.y -= 10;
    arrow.alpha = 0.0;
    FlxTween.tween(arrow, {y: arrow.y + 10, alpha: 1}, 1, {ease: FlxEase.circOut, startDelay: 0.5 + (0.2 * index)});
  }

  /**
   * Apply a small animation which moves the arrow up and fades it out.
   * Used when the song ends in Freeplay mode.
   *
   * @param index The index of the arrow in the strumline.
   * @param arrow The arrow to animate.
   */
  public function fadeOutArrow(index:Int, arrow:StrumlineNote):Void
  {
    FlxTween.tween(arrow, {y: arrow.y - 10, alpha: 0}, 0.5, {ease: FlxEase.circIn});
  }

  /**
   * Play a fade in animation on all arrows in the strumline.
   * Used when starting a song in Freeplay mode.
   */
  public function fadeInArrows():Void
  {
    for (index => arrow in this.strumlineNotes.members.keyValueIterator())
    {
      fadeInArrow(index, arrow);
    }
  }

  /**
   * Play a fade out animation on all arrows in the strumline.
   * Used when ending a song in Freeplay mode.
   */
  public function fadeOutArrows():Void
  {
    for (index => arrow in this.strumlineNotes.members.keyValueIterator())
    {
      fadeOutArrow(index, arrow);
    }
  }

  /**
   * Compare two note data objects by their strumtime.
   * @param order The order to sort the notes in.
   * @param a The first note data object.
   * @param b The second note data object.
   * @return The comparison result, based on the time of the notes.
   */
  function compareNoteData(order:Int, a:SongNoteData, b:SongNoteData):Int
  {
    return FlxSort.byValues(order, a.time, b.time);
  }

  /**
   * Compare two note sprites by their strumtime.
   * @param order The order to sort the notes in.
   * @param a The first note sprite.
   * @param b The second note sprite.
   * @return The comparison result, based on the time of the notes.
   */
  function compareNoteSprites(order:Int, a:NoteSprite, b:NoteSprite):Int
  {
    return FlxSort.byValues(order, a?.strumTime, b?.strumTime);
  }

  /**
   * Compare two hold note sprites by their strumtime.
   * @param order The order to sort the notes in.
   * @param a The first hold note sprite.
   * @param b The second hold note sprite.
   * @return The comparison result, based on the time of the notes.
   */
  function compareHoldNoteSprites(order:Int, a:SustainTrail, b:SustainTrail):Int
  {
    return FlxSort.byValues(order, a?.strumTime, b?.strumTime);
  }

  /**
   * Find the minimum Y position of the strumline.
   * Ignores the background to ensure the strumline is positioned correctly.
   * @return The minimum Y position of the strumline.
   */
  override function findMinYHelper():Float
  {
    var value:Float = Math.POSITIVE_INFINITY;
    for (member in group.members)
    {
      if (member == null) continue;
      // SKIP THE BACKGROUND
      if (member == this.background) continue;

      var minY:Float;
      if (member.flixelType == SPRITEGROUP)
      {
        minY = (cast member : FlxSpriteGroup).findMinY();
      }
      else
      {
        minY = member.y;
      }

      if (minY < value) value = minY;
    }
    return value;
  }

  /**
   * Find the maximum Y position of the strumline.
   * Ignores the background to ensure the strumline is positioned correctly.
   * @return The maximum Y position of the strumline.
   */
  override function findMaxYHelper():Float
  {
    var value:Float = Math.NEGATIVE_INFINITY;
    for (member in group.members)
    {
      if (member == null) continue;
      // SKIP THE BACKGROUND
      if (member == this.background) continue;

      var maxY:Float;
      if (member.flixelType == SPRITEGROUP)
      {
        maxY = (cast member : FlxSpriteGroup).findMaxY();
      }
      else
      {
        maxY = member.y + member.height;
      }

      if (maxY > value) value = maxY;
    }
    return value;
  }
}

/**
 * Windowed GL feed for one bypassed -3 REPEAT pend element. Repeat r sits
 * at `t0 + r*dt`; every repeat shares the same G group `data` ints (only
 * uids shift, which GL notes don't need — they die by time, not identity).
 * `nextR` is the next repeat index not yet expanded into RaidGLNotes.
 */
class RaidGLRepeatFeed
{
  public var t0:Float = 0;
  public var dt:Float = 0;
  public var n:Int = 0;
  public var gd:Array<Int> = [];
  public var nextR:Int = 0;

  public function new() {}
}
