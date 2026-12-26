package funkin.external.raid;

import funkin.data.song.SongData.SongNoteData;
import funkin.play.PlayState;
import funkin.play.notes.NoteSprite;
import funkin.play.notes.Strumline;
import funkin.util.Constants;
import flixel.FlxG;

/** Per-note callback for format-2 element expansion (see forEachGroupNote). */
typedef ElementNoteCb = Float->Int->Float->Int->Float->Void;

/**
 * Data-driven judgement tracker for `.raid` charts (Phase 7).
 *
 * Standard tap notes no longer get a `NoteSprite` when they enter the
 * render window. Instead they live here as compact records until their
 * judgement moment:
 *
 *  - auto-hit side (opponent, or player in botplay): sprite materializes
 *    when `songPosition >= note.time`
 *  - miss side: sprite materializes when `songPosition > note.time + HIT_WINDOW_MS`
 *  - human hits: `processInputQueue` materializes the chosen record on press
 *
 * Once materialized, the sprite joins `strumline.notes` and is judged by
 * PlayState's unmodified sprite loops (`checkNoteWindow`, `hitNote`,
 * `onNoteMiss`, `goodNoteHit`), so scoring, combo, stack weighting, script
 * events and hold covers keep identical semantics. Sprites are recycled by
 * the existing pool, so only ~1 frame of sprites per judged note exists.
 *
 * `compareMode` keeps the normal sprite path AND tracks records, verifying
 * predicted vs actual outcomes (used by `RAID_JUDGE_COMPARE=1`).
 */
class RaidNoteJudge
{
	public var strumline:Strumline;

	/**
	 * Pending records, sorted by note time. `datas[i]` stays `null` until
	 * the record materializes — pending records are carried as primitives
	 * (`times`/`pdata`/`pstack`/`puid`) so millions of streamed events do
	 * not each allocate a `SongNoteData`.
	 */
	public var datas:Array<SongNoteData> = [];
	var times:Array<Float> = [];
	/** Strumline data (strumlineIndex*KEY_COUNT+dir) per record — always set. */
	var pdata:Array<Int> = [];
	/** Score stack per record — always set. */
	var pstack:Array<Int> = [];
	/** Engine event uid per record — always set. */
	var puid:Array<Float> = [];
	/**
	 * Format-2 run records (see `addRunRaw`): aggregate stack sum and
	 * logical note count for descriptor-expanded groups. Both stay 0 for
	 * ordinary per-note records — `pnEvents[i] > 0` marks a run record.
	 */
	var pstackSum:Array<Float> = [];
	var pnEvents:Array<Int> = [];
	/** Parallel sprite refs — null until the note is judged/materialized. */
	var sprites:Array<Null<NoteSprite>> = [];
	/** Compare-mode: record already outcome-checked (count once). */
	var checked:Array<Bool> = [];
	var head:Int = 0;
	/**
	 * Forward-only cursor over records already evaluated for due-ness.
	 * Records are time-sorted and the due threshold grows monotonically
	 * with songPosition, so tick() only scans newly-due records instead of
	 * the whole window every frame.
	 */
	var scanCursor:Int = 0;
	var lastTickPos:Float = -1e30;

	/** Max NoteSprites materialized per `tick()` call. */
	static inline var MAX_MATERIALIZE_PER_TICK:Int = 512;

	/**
	 * `RAID_JUDGE_STRICT=1` restores the legacy per-note sprite path:
	 * every due record materializes a NoteSprite (bounded by
	 * MAX_MATERIALIZE_PER_TICK) and is judged by the vanilla sprite loops,
	 * preserving per-note script events exactly. Default mode resolves
	 * records in aggregate runs — see engine/docs/JUDGE_BATCH.md.
	 */
	public static var STRICT:Bool = Sys.getEnv("RAID_JUDGE_STRICT") != null;

	/** True while the batch resolver owns this judge (set per tick). */
	var batchActive:Bool = false;

	// Run aggregation state — reused across ticks, no per-run allocation.
	// runStack is Float (exact to 2^53) so trillion-note stack sums cannot
	// overflow the way a 32-bit Int accumulator would.
	var runActive:Bool = false;
	var runTime:Float = 0;
	var runDir:Int = 0;
	var runData:Int = 0;
	var runUid:Float = 0;
	var runStack:Float = 0;
	var runEvents:Int = 0;

	/**
	 * Aggregate accounting for records the engine expired out of the pend
	 * queue before they reached this judge (the past-due band
	 * [songStart, hitWindowStart)). Previously these were silently
	 * dropped with no miss/hit outcome. They accumulate here and flush as
	 * a single run at the top of the next tick — strictly older than
	 * every record in datas[], so ordering is preserved. Tallies are
	 * stack-linear, identical to per-note judging.
	 */
	var expActive:Bool = false;
	var expStack:Float = 0;
	var expEvents:Int = 0;
	var expFirstT:Float = 0;
	var expLastT:Float = 0;
	var expData:Int = 0;
	var expUid:Float = 0;

	/** Same-direction run boundary: gap larger than this starts a run. */
	static inline var RUN_GAP_MS:Float = 10.0;

	/**
	 * Density-bypass merge (set by Strumline when the circuit-breaker is
	 * active): batchResolve aggregates ALL due records per direction for
	 * the whole tick into one run each instead of flushing on every
	 * direction change. At >2048 notes/sec the per-run script-event and
	 * sound costs dominate the frame; merging keeps tallies/health/score
	 * stack-linear-exact while collapsing ~36k raidJudgeRun calls/sec to
	 * ~4 per tick. Only ever set while bypass is on — normal sections
	 * keep per-run ordering.
	 */
	public var mergeBypass:Bool = false;
	/** Ticks of merge hysteresis left after mergeBypass drops — the
	 *  bypass exit used to flush the whole accumulated backlog as
	 *  individual runs (~400-680ms judge spikes). While a real backlog
	 *  remains we keep merging; tallies stay exact either way. */
	static inline var MERGE_HOLD_TICKS:Int = 480;
	static inline var MERGE_HOLD_MIN_UNRESOLVED:Int = 2048;
	var mergeHoldTicks:Int = 0;
	var mgOrder:Array<Int> = [];
	var mgTime:Array<Float> = [];
	var mgDir:Array<Int> = [];
	var mgData:Array<Int> = [];
	var mgUid:Array<Float> = [];
	var mgStack:Array<Float> = [];
	var mgEvents:Array<Int> = [];

	public var compareMode:Bool = false;

	// Comparison-mode counters (logged periodically).
	var predHits:Int = 0;
	var predMisses:Int = 0;
	var actHits:Int = 0;
	var actMisses:Int = 0;
	var mismatches:Int = 0;
	var lastLogPos:Float = -999999;

	public function new(sl:Strumline)
	{
		strumline = sl;
	}

	public function reset():Void
	{
		datas.resize(0);
		times.resize(0);
		pdata.resize(0);
		pstack.resize(0);
		puid.resize(0);
		pstackSum.resize(0);
		pnEvents.resize(0);
		sprites.resize(0);
		checked.resize(0);
		head = 0;
		scanCursor = 0;
		lastTickPos = -1e30;
		batchActive = false;
		runActive = false;
		runStack = 0;
		runEvents = 0;
		runUid = 0;
		predHits = predMisses = actHits = actMisses = mismatches = 0;
		lastLogPos = -999999;
		expActive = false;
		expStack = 0;
		expEvents = 0;
		mergeHoldTicks = 0;
	}

	/**
	 * Record a judge-eligible note (standard tap, no kind, no hold length).
	 * Called from `Strumline.updateNotes` in place of `buildNoteSprite`.
	 * In compareMode the sprite is also supplied so outcomes can be verified.
	 */
	public function add(data:SongNoteData, ?sprite:Null<NoteSprite>):Void
	{
		datas.push(data);
		times.push(data.time);
		pdata.push(data.data);
		pstack.push(data.stack);
		puid.push(data.raidUid);
		pstackSum.push(0);
		pnEvents.push(0);
		sprites.push(sprite ?? null);
		checked.push(false);
	}

	/**
	 * Record a judge-eligible note from primitives — no `SongNoteData`
	 * allocation. `data` is the strumline data int (strumlineIndex*4+dir),
	 * `uid` the engine event id. `datas[i]` is filled lazily by
	 * `materialize`.
	 */
	public function addRaw(time:Float, data:Int, stack:Int, uid:Float):Void
	{
		datas.push(null);
		times.push(time);
		pdata.push(data);
		pstack.push(stack);
		puid.push(uid);
		pstackSum.push(0);
		pnEvents.push(0);
		sprites.push(null);
		checked.push(false);
	}

	/**
	 * Record an aggregate run from a format-2 BLOCK descriptor group
	 * (RUN_DESCRIPTOR_ABI.md §5/§6): `stackSum` is the group's exact
	 * integer stack sum (§3.1.1), `nEvents` its logical note count, `uid`
	 * the first note's uid. Stored as ONE record — `batchResolve` folds
	 * `pstackSum`/`pnEvents` into the run tallies, so outcomes stay
	 * stack-linear identical to per-note records at ~1/count the memory.
	 * Never used on the controlled side's may-hit window or in
	 * compare/strict mode — those expand to per-note `addRaw` instead.
	 */
	public function addRunRaw(time:Float, data:Int, lengthMs:Float,
		stackSum:Float, nEvents:Int, uid:Float):Void
	{
		datas.push(null);
		times.push(time);
		pdata.push(data);
		pstack.push(0);
		puid.push(uid);
		pstackSum.push(stackSum);
		pnEvents.push(nEvents);
		sprites.push(null);
		checked.push(false);
	}

	/**
	 * Accumulate an engine-expired band for aggregate judging. Called from
	 * `Strumline.updateNotes` after `pendExpire` reports records dropped
	 * in [songStart, hitWindowStart) — past-due for the controlled side
	 * (miss) and long-due for auto sides (hit). Flushed as one run at the
	 * next `tick`, before any live record resolves.
	 */
	public function addExpired(stackSum:Float, nEvents:Int, firstT:Float, lastT:Float, firstData:Float, firstUid:Float):Void
	{
		if (STRICT || nEvents <= 0 || stackSum <= 0) return;
		if (!expActive)
		{
			expActive = true;
			expFirstT = firstT;
			expData = Std.int(firstData);
			expUid = firstUid;
		}
		expStack += stackSum;
		expEvents += nEvents;
		expLastT = lastT;
	}

	/**
	 * Resolve accumulated expired records as one aggregate run via the
	 * same `raidJudgeRun` path live runs use — miss tallies for the
	 * controlled side, auto-hit counters for auto sides.
	 */
	function flushExpired(isControlled:Bool):Void
	{
		if (!expActive) return;
		expActive = false;
		var stackSum:Float = expStack;
		var nEvents:Int = expEvents;
		var t:Float = expLastT;
		var d:Int = expData % Strumline.KEY_COUNT;
		if (d < 0) d += Strumline.KEY_COUNT;
		var data:Int = expData;
		var uid:Float = expUid;
		expStack = 0;
		expEvents = 0;
		if (stackSum <= 0) return;
		RaidProf.count("jflush");
		var ps:PlayState = PlayState.instance;
		if (ps != null)
		{
			RaidProf.begin("jrun");
			ps.raidJudgeRun(strumline, isControlled, t, d, data, stackSum, nEvents, uid);
			RaidProf.end("jrun");
		}
	}

	/** Direction (`data % strumlineSize`) of record `i` without materializing. */
	public inline function dirAt(i:Int):Int
	{
		return pdata[i] % Strumline.KEY_COUNT;
	}

	/** Note time of record `i` without materializing. */
	public inline function timeAt(i:Int):Float
	{
		return times[i];
	}

	/**
	 * Materialize the `NoteSprite` for record `i` and hand it to the normal
	 * sprite judgement path. Idempotent — returns the existing sprite if the
	 * record was already materialized. Lazily creates the `SongNoteData`
	 * for records added via `addRaw`.
	 */
	public function materialize(i:Int):Null<NoteSprite>
	{
		if (i < head || i >= datas.length) return null;
		// Run records have no per-note identity — never sprite them.
		if (pnEvents[i] != 0) return null;
		var s:Null<NoteSprite> = sprites[i];
		if (s != null) return s;

		var data = datas[i];
		if (data == null)
		{
			data = new SongNoteData(times[i], pdata[i], 0, "");
			data.stack = pstack[i] > 0 ? pstack[i] : 1;
			data.raidUid = puid[i];
			datas[i] = data;
		}
		s = strumline.buildNoteSprite(data);
		if (s == null) return null;
		if (data.length > 0) s.holdNoteSprite = strumline.buildHoldNoteSprite(data);
		sprites[i] = s;
		strumline.onNoteIncoming.dispatch(s);
		RaidProf.count("jmat");
		return s;
	}

	/** Materialize by note-data identity (binary search on sorted times). */
	public function materializeData(data:SongNoteData):Null<NoteSprite>
	{
		var i = findData(data);
		return i < 0 ? null : materialize(i);
	}

	function findData(data:SongNoteData):Int
	{
		var lo:Int = head;
		var hi:Int = datas.length - 1;
		var t:Float = data.time;
		while (lo <= hi)
		{
			var mid:Int = (lo + hi) >> 1;
			var mt:Float = times[mid];
			if (mt < t) lo = mid + 1;
			else if (mt > t) hi = mid - 1;
			else
			{
				// Scan the equal-time run for the identical object.
				var j:Int = mid;
				while (j >= head && times[j] == t)
				{
					if (datas[j] == data) return j;
					j--;
				}
				j = mid + 1;
				while (j < datas.length && times[j] == t)
				{
					if (datas[j] == data) return j;
					j++;
				}
				return -1;
			}
		}
		return -1;
	}

	/**
	 * Indices of pending (sprite-less) records inside the may-hit window
	 * `[songPosition - HIT_WINDOW_MS, songPosition + HIT_WINDOW_MS]`.
	 * Mirrors the `mayHit` flag that `checkNoteWindow` sets on sprites.
	 */
	public function getPendingMayHit(songPosition:Float):Array<Int>
	{
		var out:Array<Int> = [];
		var w:Float = Constants.HIT_WINDOW_MS;
		var count:Int = datas.length;
		for (i in head...count)
		{
			// Run records (pnEvents != 0) carry no per-note identity —
			// they can never be hit. They only reach this side via the
			// density bypass, where they resolve as ordinary miss-runs.
			if (sprites[i] != null || pnEvents[i] != 0) continue;
			var t:Float = times[i];
			if (t < songPosition - w) continue;
			if (t > songPosition + w) break;
			out.push(i);
		}
		return out;
	}

	/**
	 * Per-frame driver, called at the top of `PlayState.processNotes`.
	 *
	 * @param songPosition current conductor song position (ms)
	 * @param isControlled `true` for the human player side (hits come from
	 *        input), `false` for auto-judged sides (opponent, botplay)
	 */
	public function tick(songPosition:Float, isControlled:Bool):Void
	{
		if (compareMode)
		{
			verify(songPosition, isControlled);
			compact(songPosition);
			return;
		}

		// Backward seek invalidates the cursor — re-evaluate from head.
		if (songPosition < lastTickPos) scanCursor = head;
		lastTickPos = songPosition;

		batchActive = !STRICT;
		RaidProf.begin("jresolve");
		// Expired-queue aggregates resolve first — strictly older than
		// every live record, so run ordering stays chronological.
		flushExpired(isControlled);
		if (batchActive) batchResolve(songPosition, isControlled);
		else legacyTick(songPosition, isControlled);
		RaidProf.end("jresolve");
		RaidProf.begin("jcompact");
		compact(songPosition);
		RaidProf.end("jcompact");
	}

	/**
	 * Legacy resolution: materialize sprites for due records under a
	 * per-tick budget; unmaterialized records can expire unresolved in
	 * `compact` (the E404C silence bug). Used when RAID_JUDGE_STRICT=1.
	 */
	function legacyTick(songPosition:Float, isControlled:Bool):Void
	{
		var count:Int = datas.length;
		var scannedFrom:Int = scanCursor;
		var missEdge:Float = Constants.HIT_WINDOW_MS;
		// Bound sprite construction per tick. Dense charts can put tens of
		// thousands of records into the due set after a lag spike; without a
		// budget a single tick materializes all of them and the frame never
		// recovers (E404C death spiral). Deferred records simply materialize
		// on subsequent frames — auto-side hits are perfect regardless of a
		// few frames' delay, and the miss side was already late by definition.
		var budget:Int = MAX_MATERIALIZE_PER_TICK;
		var i:Int = scanCursor;
		while (i < count)
		{
			var t:Float = times[i];
			// Due check identical to the old full scan: controlled side
			// materializes once the hit window closes; auto side at t.
			var due:Bool = isControlled
				? songPosition > t + missEdge
				: songPosition >= t;
			if (!due) break; // times sorted — nothing later can be due
			if (sprites[i] == null)
			{
				// Run records (format 2) carry no per-note identity —
				// they only exist when batchResolve is active, but never
				// materialize one defensively.
				if (pnEvents[i] > 0) { i++; continue; }
				if (budget <= 0) break; // resume here next tick
				materialize(i);
				budget--;
			}
			i++;
		}
		scanCursor = i;
		RaidProf.count("jscan", scanCursor - scannedFrom);
	}

	/**
	 * Batch resolution: every due record is resolved analytically — no
	 * sprite, no SongNoteData — and contiguous same-direction runs are
	 * aggregated into a single PlayState callback. Tallies/score/combo are
	 * linear in `stack`, so run aggregates are bit-identical to per-note
	 * processing; health is applied per event. See JUDGE_BATCH.md.
	 */
	function batchResolve(songPosition:Float, isControlled:Bool):Void
	{
		if (mergeBypass)
		{
			mergeHoldTicks = MERGE_HOLD_TICKS;
			batchResolveMerged(songPosition, isControlled);
			return;
		}
		if (mergeHoldTicks > 0 && datas.length - scanCursor > MERGE_HOLD_MIN_UNRESOLVED)
		{
			mergeHoldTicks--;
			batchResolveMerged(songPosition, isControlled);
			return;
		}
		mergeHoldTicks = 0;
		var count:Int = datas.length;
		var scannedFrom:Int = scanCursor;
		var missEdge:Float = Constants.HIT_WINDOW_MS;
		var i:Int = scanCursor;
		while (i < count)
		{
			var t:Float = times[i];
			var due:Bool = isControlled
				? songPosition > t + missEdge
				: songPosition >= t;
			if (!due) break; // times sorted — nothing later can be due
			if (sprites[i] != null)
			{
				// Sprite-owned record (input hit, hold path): the sprite
				// loops own its outcome. Run boundary to preserve order.
				flushRun(isControlled);
				i++;
				continue;
			}
			var d:Int = dirAt(i);
			// Runs break on direction change or a time gap so the
			// representative script event stays meaningful. Flushes are
			// unbounded — tallies must stay exact — but PlayState caps
			// actual script-event dispatch via raidEventBudget.
			if (runActive && (d != runDir || t - runTime > RUN_GAP_MS))
				flushRun(isControlled);
			if (!runActive)
			{
				runActive = true;
				runTime = t;
				runDir = d;
				runData = pdata[i];
				runUid = puid[i];
			}
			var ne:Int = pnEvents[i];
			if (ne > 0)
			{
				// Format-2 run record: pstackSum is already the group's
				// exact stack sum; pnEvents its logical note count.
				runStack += pstackSum[i];
				runEvents += ne;
			}
			else
			{
				var s:Int = pstack[i];
				runStack += s > 0 ? s : 1;
				runEvents++;
			}
			i++;
		}
		flushRun(isControlled);
		scanCursor = i;
		RaidProf.count("jscan", scanCursor - scannedFrom);
		RaidProf.count("jres", scanCursor - scannedFrom);
	}

	/**
	 * Apply the open run's aggregate outcome via PlayState. Runs are
	 * flushed in record (time) order; sprite-owned records force a flush
	 * first so aggregated effects never reorder around sprite-judged ones.
	 */
	function flushRun(isControlled:Bool):Void
	{
		if (!runActive) return;
		runActive = false;
		var stackSum:Float = runStack;
		var nEvents:Int = runEvents;
		var uid:Float = runUid;
		runStack = 0;
		runEvents = 0;
		if (stackSum <= 0) return;
		RaidProf.count("jflush");
		var ps:PlayState = PlayState.instance;
		if (ps != null)
		{
			RaidProf.begin("jrun");
			ps.raidJudgeRun(strumline, isControlled, runTime, runDir,
				runData, stackSum, nEvents, uid);
			RaidProf.end("jrun");
		}
	}

	/**
	 * Density-bypass resolution: accumulate every due record into one
	 * aggregate per direction for the whole tick, then flush each once.
	 * Stack sums stay exact (Float, integer-valued); ordering within a
	 * direction is preserved by first-seen flush order. Only active while
	 * Strumline's density circuit-breaker is engaged — see mergeBypass.
	 */
	function batchResolveMerged(songPosition:Float, isControlled:Bool):Void
	{
		var count:Int = datas.length;
		var scannedFrom:Int = scanCursor;
		var missEdge:Float = Constants.HIT_WINDOW_MS;
		var i:Int = scanCursor;
		if (mgTime.length < Strumline.KEY_COUNT)
		{
			for (k in 0...Strumline.KEY_COUNT)
			{
				mgTime.push(0);
				mgDir.push(0);
				mgData.push(0);
				mgUid.push(0);
				mgStack.push(0);
				mgEvents.push(0);
			}
		}
		mgOrder.resize(0);
		while (i < count)
		{
			var t:Float = times[i];
			var due:Bool = isControlled
				? songPosition > t + missEdge
				: songPosition >= t;
			if (!due) break;
			if (sprites[i] != null)
			{
				// Sprite-owned record: flush accumulated runs first so
				// ordering around it is preserved, then skip it.
				flushMerged(isControlled);
				i++;
				continue;
			}
			var d:Int = dirAt(i);
			if (d < 0) d += Strumline.KEY_COUNT;
			// mgStack[d] == 0 doubles as the unseen marker — every record
			// contributes stack >= 1, so a seen direction is always > 0.
			if (mgStack[d] == 0)
			{
				mgOrder.push(d);
				mgTime[d] = t;
				mgDir[d] = d;
				mgData[d] = pdata[i];
				mgUid[d] = puid[i];
			}
			var ne:Int = pnEvents[i];
			if (ne > 0)
			{
				mgStack[d] += pstackSum[i];
				mgEvents[d] += ne;
			}
			else
			{
				var s:Int = pstack[i];
				mgStack[d] += s > 0 ? s : 1;
				mgEvents[d]++;
			}
			i++;
		}
		flushMerged(isControlled);
		scanCursor = i;
		RaidProf.count("jscan", scanCursor - scannedFrom);
		RaidProf.count("jres", scanCursor - scannedFrom);
	}

	function flushMerged(isControlled:Bool):Void
	{
		for (k in 0...mgOrder.length)
		{
			var d:Int = mgOrder[k];
			var stackSum:Float = mgStack[d];
			var nEvents:Int = mgEvents[d];
			mgStack[d] = 0;
			mgEvents[d] = 0;
			if (stackSum <= 0) continue;
			RaidProf.count("jflush");
			var ps:PlayState = PlayState.instance;
			if (ps != null)
			{
				RaidProf.begin("jrun");
				ps.raidJudgeRun(strumline, isControlled, mgTime[d],
					mgDir[d], mgData[d], stackSum, nEvents, mgUid[d]);
				RaidProf.end("jrun");
			}
		}
		mgOrder.resize(0);
	}

	function compact(songPosition:Float):Void
	{
		var travel:Float = travelMs();
		var count:Int = datas.length;
		// Records are retired two ways:
		//  - far-past notes that never materialized (stalled path)
		//  - materialized records whose sprite has been judged — the
		//    sprite carries the outcome from here on, so keeping the
		//    record for the full scroll-off travel window just wastes
		//    memory on dense charts (records ≈ density × travel).
		// Compare mode keeps records until travel-past so `checked`
		// accounting stays intact.
		var retireJudged:Bool = !compareMode;
		while (head < count)
		{
			// Batch mode: every record below scanCursor is resolved —
			// either aggregated sprite-free or skipped as sprite-owned
			// (whose sprite the vanilla loops judge independently). They
			// retire immediately instead of lingering for travelMs.
			if (batchActive && head < scanCursor) { head++; continue; }
			if (times[head] < songPosition - travel) { head++; continue; }
			if (retireJudged)
			{
				var s:Null<NoteSprite> = sprites[head];
				if (s != null && (s.hasBeenHit || s.hasMissed ||
					s.handledMiss || !s.alive)) { head++; continue; }
			}
			break;
		}
		// head may have passed scanCursor — never rescan retired records.
		if (scanCursor < head) scanCursor = head;
		if (head >= 32768)
		{
			RaidProf.count("jsplice", head);
			var removed:Int = head;
			datas.splice(0, head);
			times.splice(0, head);
			pdata.splice(0, head);
			pstack.splice(0, head);
			puid.splice(0, head);
			pstackSum.splice(0, head);
			pnEvents.splice(0, head);
			sprites.splice(0, head);
			checked.splice(0, head);
			head = 0;
			// Splice shifted every index down by `removed`.
			scanCursor = scanCursor > removed ? scanCursor - removed : 0;
		}
	}

	/** Milliseconds of song time for a note to scroll completely off screen. */
	function travelMs():Float
	{
		var pxPerMs:Float = 0.45 * strumline.scrollSpeed;
		if (pxPerMs <= 0.0001) return 60000;
		return (FlxG.height + 1024) / pxPerMs;
	}

	/**
	 * Comparison-mode verification: records were added alongside real
	 * sprites, so compare the engine's predicted outcome against the actual
	 * sprite judgement. Predictions: auto side hits at `t`, everyone misses
	 * at `t + HIT_WINDOW_MS`; controlled side hits must land inside the
	 * window. Mismatches are traced as `RAID-JUDGE-MISMATCH`.
	 */
	function verify(songPosition:Float, isControlled:Bool):Void
	{
		var count:Int = datas.length;
		var w:Float = Constants.HIT_WINDOW_MS;
		for (i in head...count)
		{
			if (checked[i]) continue;
			var s:Null<NoteSprite> = sprites[i];
			if (s == null) continue;
			if (s.noteData != datas[i]) { checked[i] = true; continue; }
			var t:Float = times[i];

			if (s.hasBeenHit)
			{
				checked[i] = true;
				actHits++;
				if (!isControlled)
				{
					// Auto side must hit at strumTime, inside the window.
					if (songPosition < t - w || songPosition > t + w)
					{
						mismatches++;
						trace('RAID-JUDGE-MISMATCH autohit-oob t=${datas[i].time} pos=${songPosition}');
					}
					else predHits++;
				}
				else
				{
					// Controlled side: hit must be inside the window.
					if (songPosition < t - w || songPosition > t + w)
					{
						mismatches++;
						trace('RAID-JUDGE-MISMATCH hit-oob t=${datas[i].time} pos=${songPosition}');
					}
					else predHits++;
				}
			}
			else if (s.hasMissed || s.handledMiss)
			{
				checked[i] = true;
				actMisses++;
				// Misses are only legal after the window closes.
				if (songPosition <= t + w)
				{
					mismatches++;
					trace('RAID-JUDGE-MISMATCH early-miss t=${datas[i].time} pos=${songPosition}');
				}
				else predMisses++;
			}
			else if (songPosition > t + w + 500)
			{
				// Far past the window with no outcome — sprite path stalled.
				checked[i] = true;
				mismatches++;
				trace('RAID-JUDGE-MISMATCH no-outcome t=${datas[i].time} pos=${songPosition}');
			}
		}

		if (songPosition - lastLogPos > 2000)
		{
			lastLogPos = songPosition;
			trace('RAID-JUDGE-CMP predH=$predHits actH=$actHits predM=$predMisses actM=$actMisses mism=$mismatches');
		}
	}

	// ---- format-2 pend element decode (RUN_DESCRIPTOR_ABI.md §3) --------
	// `pp` is the pend base pointer (RaidEngine.pendPtr), `off` a double
	// offset into it. All decode is exact integer/Float64 math — expanded
	// records are bit-identical to format-1 literals.

	/**
	 * Logical note count of the element at `off` (literals = 1, RUN =
	 * count, BLOCK = sum of group counts). 0 on a corrupt tag.
	 */
	public static function elemLogical(pp:cpp.Pointer<Float>, off:Int):Int
	{
		var tag:Float = pp[off];
		if (tag >= 0) return 1;
		if (tag == -2.0) return Std.int(pp[off + 3]);
		if (tag == -3.0)
			return Std.int(pp[off + 3]) * elemBodyLogical(pp, off + 6,
				Std.int(pp[off + 5]));
		if (tag != -1.0) return 0;
		return elemBodyLogical(pp, off + 3, Std.int(pp[off + 2]));
	}

	/** Logical notes in a BLOCK/REPEAT group section: `G` groups at `gc`. */
	static function elemBodyLogical(pp:cpp.Pointer<Float>, gc:Int,
		G:Int):Int
	{
		var n:Int = 0;
		var c:Int = gc;
		for (g in 0...G)
		{
			n += Std.int(pp[c + 2]);
			var excN:Int = Std.int(pp[c + 6]);
			var segPos:Int = c + 7 + 2 * excN;
			c = segPos + 1 + 3 * Std.int(pp[segPos]);
		}
		return n;
	}

	/** Offset just past the BLOCK group starting at `gc`. */
	public static function groupEnd(pp:cpp.Pointer<Float>, gc:Int):Int
	{
		var excN:Int = Std.int(pp[gc + 6]);
		var segPos:Int = gc + 7 + 2 * excN;
		return segPos + 1 + 3 * Std.int(pp[segPos]);
	}

	/** First uid of the BLOCK group at `gc` (segment 0 covers index 0). */
	public static function groupUid0(pp:cpp.Pointer<Float>, gc:Int):Float
	{
		var excN:Int = Std.int(pp[gc + 6]);
		var segPos:Int = gc + 7 + 2 * excN;
		return pp[segPos + 2];
	}

	/**
	 * Exact integer stack sum of the BLOCK group at `gc`
	 * (§3.1.1): `count*stack0 + step*count*(count-1)/2` plus exception
	 * deltas `stackValue - base(indexDelta)`. Exact in Float64.
	 */
	public static function blockStackSum(pp:cpp.Pointer<Float>, gc:Int):Float
	{
		var count:Int = Std.int(pp[gc + 2]);
		var stack0:Float = pp[gc + 4];
		var stackStep:Float = pp[gc + 5];
		var excN:Int = Std.int(pp[gc + 6]);
		var sum:Float = count * stack0 +
			stackStep * count * (count - 1) / 2;
		var excs:Int = gc + 7;
		for (k in 0...excN)
		{
			var idx:Int = Std.int(pp[excs + k * 2]);
			var val:Float = pp[excs + k * 2 + 1];
			sum += val - (stack0 + idx * stackStep);
		}
		return sum;
	}

	/**
	 * Expand one BLOCK group to per-note records via `cb`, in index order.
	 * Stack modes CONST/ARITH/EXC and uid segments are decoded per §3.1 —
	 * output is bit-identical to the equivalent format-1 literals.
	 */
	public static function forEachGroupNote(pp:cpp.Pointer<Float>, gc:Int,
		gEnd:Int, t:Float, cb:ElementNoteCb,
		uidBias:Float = 0):Void
	{
		var data:Int = Std.int(pp[gc]);
		var lengthMs:Float = pp[gc + 1];
		var count:Int = Std.int(pp[gc + 2]);
		var stack0:Float = pp[gc + 4];
		var stackStep:Float = pp[gc + 5];
		var excN:Int = Std.int(pp[gc + 6]);
		var segPos:Int = gc + 7 + 2 * excN;
		var segs:Int = segPos + 1;
		var segN:Int = Std.int(pp[segPos]);
		var excs:Int = gc + 7;
		var excIdx:Int = 0;
		var segIdx:Int = 0;
		var segStart:Float = pp[segs];
		var segUid:Float = pp[segs + 1];
		var segStep:Float = pp[segs + 2];
		var nextStart:Float = segN > 1 ? pp[segs + 3] : 1e30;
		for (i in 0...count)
		{
			var stack:Float = stack0 + i * stackStep;
			while (excIdx < excN)
			{
				var eidx:Int = Std.int(pp[excs + excIdx * 2]);
				if (eidx > i) break;
				if (eidx == i) stack = pp[excs + excIdx * 2 + 1];
				excIdx++;
			}
			while (i >= nextStart && segIdx + 1 < segN)
			{
				segIdx++;
				segs += 3;
				segStart = pp[segs];
				segUid = pp[segs + 1];
				segStep = pp[segs + 2];
				nextStart = segIdx + 1 < segN ? pp[segs + 3] : 1e30;
			}
			cb(t, data, lengthMs, Std.int(stack),
				segUid + (i - segStart) * segStep + uidBias);
		}
	}

	/**
	 * Expand a whole format-2 element at `off` to per-note callbacks.
	 * Literals pass through; BLOCK iterates groups; RUN expands its
	 * arithmetic progression (the C++ emitter never produces RUN today —
	 * this path is defensive). `sz` is the element size from
	 * RaidEngine.pendElemSize. RUN notes past the caller's render window
	 * are still delivered — the element cannot be partially consumed.
	 */
	public static function forEachElementNote(pp:cpp.Pointer<Float>, off:Int,
		sz:Int, cb:ElementNoteCb):Void
	{
		var tag:Float = pp[off];
		if (tag >= 0)
		{
			cb(pp[off], Std.int(pp[off + 1]), pp[off + 2],
				Std.int(pp[off + 3]), pp[off + 4]);
			return;
		}
		if (tag == -2.0)
		{
			var t0:Float = pp[off + 1];
			var dt:Float = pp[off + 2];
			var count:Int = Std.int(pp[off + 3]);
			var data:Int = Std.int(pp[off + 4]);
			var len:Float = pp[off + 5];
			var s0:Float = pp[off + 6];
			var ss:Float = pp[off + 7];
			var u0:Float = pp[off + 8];
			var us:Float = pp[off + 9];
			for (i in 0...count)
				cb(t0 + i * dt, data, len, Std.int(s0 + i * ss), u0 + i * us);
			return;
		}
		if (tag == -3.0)
		{
			// REPEAT: R identical BLOCK bodies at stride dt; repeat r
			// sits at t0 + r*dt with every uid shifted by r*uStep.
			var t0:Float = pp[off + 1];
			var dt:Float = pp[off + 2];
			var R:Int = Std.int(pp[off + 3]);
			var uStep:Float = pp[off + 4];
			var G:Int = Std.int(pp[off + 5]);
			var gc:Int = off + 6;
			for (r in 0...R)
			{
				var rt:Float = t0 + r * dt;
				var ub:Float = r * uStep;
				for (g in 0...G)
				{
					var gEnd:Int = groupEnd(pp, gc);
					forEachGroupNote(pp, gc, gEnd, rt, cb, ub);
					gc = gEnd;
				}
			}
			return;
		}
		if (tag != -1.0) return;
		var t:Float = pp[off + 1];
		var G:Int = Std.int(pp[off + 2]);
		var gc:Int = off + 3;
		for (g in 0...G)
		{
			var gEnd:Int = groupEnd(pp, gc);
			forEachGroupNote(pp, gc, gEnd, t, cb);
			gc = gEnd;
		}
	}
}
