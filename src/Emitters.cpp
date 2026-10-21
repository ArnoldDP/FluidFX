#include "Emitters.h"

#include "BoneTracker.h"
#include "FluidRenderer.h"

namespace FluidFX
{
	namespace
	{
		RE::NiPoint3 Normalized(const RE::NiPoint3& v)
		{
			float l = v.Length();
			return l > 1e-6f ? v / l : RE::NiPoint3(0, 0, 1);
		}

		RE::NiPoint3 Cross(const RE::NiPoint3& a, const RE::NiPoint3& b)
		{
			return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
		}
	}

	void Emitters::Start(RE::Actor* a_actor, const Binding& a_binding, float a_intensity)
	{
		if (!a_actor) {
			return;
		}
		auto cfg = Config::Get();
		Emitter em;
		{
			std::scoped_lock cl(cfg->lock);
			em.profileIndex = std::max(cfg->FindProfile(a_binding.profile), 0);
			if (cfg->profiles.empty()) {
				return;
			}
			em.budget = std::max(cfg->profiles[em.profileIndex].particleCount, 1);
		}
		em.actor = a_actor->CreateRefHandle();
		for (auto& ph : em.phase) {
			ph = std::uniform_real_distribution<float>(0.0f, 6.2831853f)(rng);
		}
		em.binding = a_binding;
		em.intensity = std::clamp(a_intensity, 0.1f, 3.0f);

		std::scoped_lock l(lock);
		auto rand = [&](float a, float b) { return std::uniform_real_distribution<float>(std::min(a, b), std::max(a, b))(rng); };
		if (a_binding.pattern == Pattern::kFlow) {
			em.pulses.push_back({ 0.0f, std::max(a_binding.flowDuration, 0.1f), 1.0f });
		} else {
			int lo = std::max(1, a_binding.pulsesMin);
			int hi = std::max(lo, a_binding.pulsesMax);
			int n = std::uniform_int_distribution<int>(lo, hi)(rng);
			float t = 0.0f;
			for (int i = 0; i < n; ++i) {
				float dur = std::max(a_binding.pulseDuration, 0.02f) * rand(0.8f, 1.2f);
				float inten = std::max(0.25f, 1.0f - a_binding.intensityFalloff * i);
				em.pulses.push_back({ t, dur, inten });
				t += dur + rand(a_binding.intervalMin, a_binding.intervalMax);
			}
		}
		logger::info("emit '{}' on {:08X} ({} pulses, intensity {:.2f}, profile {})", a_binding.eventName,
			a_actor->GetFormID(), em.pulses.size(), em.intensity, a_binding.profile);
		emitters.push_back(std::move(em));
	}

	void Emitters::StopAll()
	{
		std::scoped_lock l(lock);
		emitters.clear();
	}

	std::size_t Emitters::ActiveCount()
	{
		std::scoped_lock l(lock);
		return emitters.size();
	}

	bool Emitters::ResolveNode(Emitter& a_em, RE::Actor* a_actor)
	{
		if (a_em.node && a_em.node->parent) {
			return true;
		}
		a_em.node.reset();
		auto root = a_actor->Get3D();
		if (!root) {
			return false;
		}
		for (auto& name : a_em.binding.nodes) {
			if (auto obj = root->GetObjectByName(RE::BSFixedString(name))) {
				a_em.node = RE::NiPointer<RE::NiAVObject>(obj);
				return true;
			}
		}
		return false;
	}

	void Emitters::Update(float a_dt)
	{
		auto renderer = FluidRenderer::Get();
		auto cfg = Config::Get();

		std::scoped_lock l(lock);
		if (emitters.empty() || a_dt <= 0.0f) {
			return;
		}

		std::vector<Profile> profiles;
		float                kernelScale = 4.0f;
		{
			std::scoped_lock cl(cfg->lock);
			profiles = cfg->profiles;
			kernelScale = cfg->settings.pbfKernelScale;
		}
		if (profiles.empty()) {
			emitters.clear();
			return;
		}

		auto rand01 = [&]() { return std::uniform_real_distribution<float>(0.0f, 1.0f)(rng); };

		for (auto it = emitters.begin(); it != emitters.end();) {
			auto& em = *it;
			em.elapsed += a_dt;

			auto actorPtr = em.actor.get();
			auto actor = actorPtr.get();
			BoneTracker::Get()->RequestActor(em.actor);  // keep the emitting actor's bones tracked
			float end = em.pulses.empty() ? 0.0f : em.pulses.back().start + em.pulses.back().duration;
			if (!actor || em.elapsed > end || em.budget <= 0 || !ResolveNode(em, actor)) {
				if (!actor || em.elapsed > end || em.budget <= 0) {
					it = emitters.erase(it);
					continue;
				}
				++it;
				continue;
			}

			// which pulse is active
			int active = -1;
			for (int i = 0; i < static_cast<int>(em.pulses.size()); ++i) {
				auto& p = em.pulses[i];
				if (em.elapsed >= p.start && em.elapsed < p.start + p.duration) {
					active = i;
					break;
				}
			}

			const auto& world = em.node->world;
			RE::NiPoint3 offset(em.binding.localOffset[0], em.binding.localOffset[1], em.binding.localOffset[2]);
			RE::NiPoint3 origin = world.translate + world.rotate * offset * world.scale;
			RE::NiPoint3 dir = Normalized(world.rotate * RE::NiPoint3(em.binding.localDir[0], em.binding.localDir[1], em.binding.localDir[2]));
			RE::NiPoint3 inheritVel = em.hasLastOrigin ? (origin - em.lastOrigin) / a_dt : RE::NiPoint3();
			if (inheritVel.Length() > 600.0f) {  // teleports / animation snaps
				inheritVel = RE::NiPoint3();
			}
			RE::NiPoint3 prevOrigin = em.hasLastOrigin ? em.lastOrigin : origin;
			// Aim and inherited velocity are low-passed and interpolated across the frame's rows. Read
			// raw per frame, their jitter gave each frame's batch a slightly different launch velocity,
			// so batches drifted apart in flight and the stream turned into a ladder of short rungs.
			if (!em.hasLastOrigin) {
				em.smoothDir = em.prevDir = dir;
				em.smoothVel = em.prevVel = inheritVel;
			} else {
				em.prevDir = em.smoothDir;
				em.prevVel = em.smoothVel;
				const float k = 1.0f - std::exp(-a_dt / 0.06f);
				em.smoothDir = Normalized(em.smoothDir + (dir - em.smoothDir) * k);
				em.smoothVel = em.smoothVel + (inheritVel - em.smoothVel) * k;
			}
			dir = em.smoothDir;
			em.lastOrigin = origin;
			em.hasLastOrigin = true;

			if (active < 0) {
				em.currentPulse = -1;
				em.accumulator = 0.0f;
				++it;
				continue;
			}
			if (active != em.currentPulse) {
				em.currentPulse = active;
				em.lastSerial.fill(0);  // new pulse starts new strands
				// no two spurts alike
				em.pulseSpeed = 0.85f + 0.3f * rand01();
				em.pulseWidth = 0.7f + 0.5f * rand01();
				em.pulseTwist = rand01() * 6.2831853f;
			}

			const auto& pr = profiles[std::min<std::size_t>(em.profileIndex, profiles.size() - 1)];
			const auto& pulse = em.pulses[active];
			const bool  spurt = em.binding.pattern != Pattern::kFlow;
			const float u = std::clamp((em.elapsed - pulse.start) / pulse.duration, 0.0f, 1.0f);

			float inten = pulse.intensity * em.intensity;
			if (!spurt) {
				float envelope = std::min(1.0f, u * 6.0f) * std::min(1.0f, (1.0f - u) * 3.0f);
				inten *= envelope * (0.8f + 0.2f * std::sin(em.elapsed * 9.0f) + 0.1f * std::sin(em.elapsed * 23.0f));
			} else {
				inten *= 1.0f - 0.5f * u;  // a spurt hits hard then eases off
			}
			inten = std::max(inten, 0.0f);

			// Spurt anatomy: a dense, heavy head glob, a full body, and a slow tail that the rope
			// links stretch out behind the body until it snaps.
			float head = spurt ? pr.headSize * (1.0f - std::clamp(u / 0.15f, 0.0f, 1.0f)) : 0.0f;
			float tail = spurt ? pr.tailDribble * std::clamp((u - 0.7f) / 0.3f, 0.0f, 1.0f) : 0.0f;
			float densityMul = 1.0f + 1.5f * head;
			float sizeMul = (1.0f + 0.5f * head) * (1.0f - 0.55f * tail);
			float speedMul = em.pulseSpeed * (1.0f - 0.12f * head) * (1.0f - 0.85f * tail);

			const int strands = std::clamp(pr.strands, 1, Emitter::kMaxStrands);
			// rows per second: one particle per strand each row, same total density as before
			float rowRate = pr.sprayDensity * inten * densityMul / strands;
			if (pr.stream.matchedSpacing) {
				// Matched spacing: one row per rest spacing of travel, so a shot leaves already at the
				// spacing the solver wants instead of packed tight and bursting apart. The solver's rest
				// spacing is half its neighbour radius, which comes from the largest particle in use.
				float maxSize = 0.1f;
				for (auto& q : profiles) {
					maxSize = std::max(maxSize, q.particleSize);
				}
				const float rest = maxSize * std::clamp(kernelScale, 2.0f, 8.0f) * 0.5f;
				const float spacing = std::max(rest * std::max(pr.stream.spacing, 0.05f), 0.01f);
				const float travel = std::max(pr.speed * (0.55f + 0.45f * std::min(inten, 1.5f)) * speedMul, 1.0f);
				rowRate = inten > 0.0f ? travel / spacing * densityMul : 0.0f;
			}
			em.accumulator += rowRate * a_dt;
			int rows = std::min(static_cast<int>(em.accumulator), em.budget / strands);
			rows = std::min(rows, 4096 / strands);
			em.accumulator -= static_cast<float>(rows);
			if (rows <= 0) {
				++it;
				continue;
			}
			const int n = rows * strands;
			em.budget -= n;

			// cone around the emission axis; tightness 1 = straight line
			float coneHalf = (1.0f - std::clamp(pr.sprayTightness, 0.0f, 1.0f)) * 0.6f;  // radians
			RE::NiPoint3 helper = std::abs(dir.z) < 0.9f ? RE::NiPoint3(0, 0, 1) : RE::NiPoint3(1, 0, 0);
			RE::NiPoint3 t1 = Normalized(Cross(dir, helper));
			RE::NiPoint3 t2 = Cross(dir, t1);

			// Stream direction wanders smoothly over time; per-particle scatter shrinks as fluid
			// gets stringier, so consecutive particles stay together and form ropes and ribbons.
			const float string = std::clamp(pr.stringiness, 0.0f, 1.0f);
			const float scatter = 1.0f - string * 0.9f;

			float maxLife = pr.airLifetime + (pr.absorbRate > 0.001f ? 1.0f / pr.absorbRate : 120.0f) + 2.0f;
			uint32_t first = renderer->AllocSlots(static_cast<uint32_t>(n));
			uint32_t cap = renderer->Capacity();

			std::vector<GPUSpawn> spawns;
			spawns.reserve(n);
			for (int r = 0; r < rows; ++r) {
				float sub = (r + 0.5f + (rand01() - 0.5f) * scatter) / rows;  // spread rows across the frame
				float tt = em.elapsed - a_dt * (1.0f - sub);
				// smooth wobble of the whole stream (the cone), plus a little scatter per row
				float wx = 0.65f * std::sin(tt * 5.3f + em.phase[0]) + 0.35f * std::sin(tt * 11.7f + em.phase[1]);
				float wy = 0.65f * std::sin(tt * 4.1f + em.phase[2]) + 0.35f * std::sin(tt * 9.3f + em.phase[3]);
				float ang = rand01() * 6.2831853f;
				float rad = coneHalf * std::sqrt(rand01()) * scatter;
				RE::NiPoint3 wobble = (t1 * wx + t2 * wy) * std::tan(coneHalf * (1.0f - scatter * 0.5f));
				RE::NiPoint3 rowDir = Normalized(em.prevDir + (em.smoothDir - em.prevDir) * sub);
				RE::NiPoint3 rowInherit = em.prevVel + (em.smoothVel - em.prevVel) * sub;
				RE::NiPoint3 d = Normalized(rowDir + wobble + (t1 * std::cos(ang) + t2 * std::sin(ang)) * std::tan(rad));
				float surge = 1.0f + 0.07f * std::sin(tt * 13.0f + em.phase[0]);
				float speed = pr.speed * (0.55f + 0.45f * std::min(inten, 1.5f)) * surge * speedMul;

				// the bundle's sideways axis twists slowly as it's emitted, so the ribbon turns in flight
				float theta = em.pulseTwist + pr.twist * tt;
				RE::NiPoint3 side = Normalized(t1 * std::cos(theta) + t2 * std::sin(theta));
				side = Normalized(side - d * (side * d));
				// the ribbon leaves the source as one line; it fans out to this width in flight
				float width = pr.ribbonWidth * em.pulseWidth * sizeMul;
				float spacing = strands > 1 ? width / (strands - 1) : 0.0f;
				const float birthSpacing = std::min(0.04f, spacing);
				RE::NiPoint3 centre = prevOrigin + (origin - prevOrigin) * sub;

				uint32_t rowFirstSlot = (first + r * strands) % cap;
				for (int k = 0; k < strands; ++k) {
					float o = strands > 1 ? static_cast<float>(k) / (strands - 1) - 0.5f : 0.0f;
					RE::NiPoint3 vel = d * speed * (1.0f + (rand01() - 0.5f) * 0.12f * scatter) + rowInherit;
					RE::NiPoint3 pos = centre + side * (o * birthSpacing * (strands - 1)) + vel * ((1.0f - sub) * a_dt);

					GPUSpawn s{};
					s.pos[0] = pos.x;
					s.pos[1] = pos.y;
					s.pos[2] = pos.z;
					s.vel[0] = vel.x;
					s.vel[1] = vel.y;
					s.vel[2] = vel.z;
					s.slot = (rowFirstSlot + k) % cap;
					s.profile = static_cast<uint32_t>(em.profileIndex);
					s.serial = serial++;
					if (serial == 0) {
						serial = 1;
					}
					// along the strand: the particle this strand emitted last
					s.parent = em.lastSlot[k];
					s.parentSerial = em.lastSerial[k];
					s.rest = em.lastSerial[k] ? pos.GetDistance(em.lastSpawnPos[k]) : 0.0f;
					// across the ribbon: the neighbouring strand's particle from this same row
					if (k > 0) {
						const auto& nb = spawns.back();
						s.sideSlot = nb.slot;
						s.sideSerial = nb.serial;
						s.sideRest = birthSpacing;
						s.sideMax = spacing;
					}
					s.fanOffset = o * width;  // the fan-out pushes it here, symmetric about the centre line
					s.side[0] = side.x;
					s.side[1] = side.y;
					s.side[2] = side.z;
					// thinner strands toward the ribbon's edges; head glob and tail scale the whole row
					float edge = strands > 1 ? 1.0f - 0.35f * std::abs(o) * 2.0f : 1.0f;
					s.radius = pr.particleSize * sizeMul * edge * (1.0f + (rand01() - 0.5f) * 0.3f * scatter);
					em.lastSpawnPos[k] = pos;
					em.lastSlot[k] = s.slot;
					em.lastSerial[k] = s.serial;
					spawns.push_back(s);
				}
			}
			renderer->QueueSpawns(std::move(spawns), maxLife);
			++it;
		}
	}
}
