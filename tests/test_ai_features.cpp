#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../gateway/include/ai_features.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter" // Generated emlearn code; keep model bytes unchanged.
#include "../gateway/include/coldbox_rf_model.h"
#include "../gateway/include/gateway_shock_model.h"
#pragma GCC diagnostic pop

static int checks = 0;
#define CHECK(x) do { ++checks; assert(x); } while (0)
static bool near(float a, float b, float eps = 0.0002f) { return fabsf(a-b) < eps; }

int main() {
  using namespace ColdBoxAI;
  NodeFeatureWindow first, second;
  float f[8] = {};
  for (unsigned i=0; i<59; ++i) {
    CHECK(!first.push(10+i*.1f, 21.25f, 65.75f, i%2?200:100, false, 0, i*1000, f));
  }
  CHECK(first.push(15.9f, 21.25f, 65.75f, 200, true, 1234, 59000, f));
  CHECK(near(f[0],15.9f) && near(f[1],21.25f) && near(f[2],65.75f));
  CHECK(near(f[3],1.0f/3.0f)); // Fixed baseline = 150, not rounded int16.
  CHECK(near(f[4],14.45f)); // mean samples 30..59, exactly 30 samples.
  CHECK(near(f[5],3.0f));  // diff(30), not diff(29).
  CHECK(f[6]==1 && near(f[7],1.234f));
  CHECK(!first.push(20,20,60,200,false,0,59999,f)); // Same second.
  CHECK(first.push(16,20,60,300,false,0,60000,f));
  CHECK(near(f[3],1.0f)); // Baseline frozen after first 60, NOT moving.
  CHECK(first.push(16.2f,20,60,300,false,0,62000,f)); // One bounded forward-fill.
  CHECK(!second.push(20,20,60,900,false,0,0,f));
  CHECK(second.baselineSamples()==1 && first.baselineSamples()==60); // per-node state.
  CHECK(!first.push(17,20,60,300,false,0,70000,f)); // Large gap -> warm-up.
  CHECK(first.baselineSamples()==1);
  first.reset(); CHECK(first.baselineSamples()==0); // Node reboot.
  CHECK(!first.push(NAN,20,60,300,false,0,0,f));
  CHECK(!first.push(20,20,101,300,false,0,0,f));
  for(unsigned i=0;i<60;++i) CHECK(!first.push(20,20,60,0,false,0,i*1000,f));
  CHECK(first.baselineSamples()==0); // Do not freeze a dead baseline forever.

  ShockFeatureWindow motion;
  ShockFeatures features;
  for(unsigned i=0;i<24;++i) CHECK(!motion.push(.9f+i*.01f, 2.0f, 1000000+i*20000, features));
  CHECK(motion.push(1.14f,2.0f,1480000,features));
  CHECK(near(features.values[0],1.02f));
  CHECK(near(features.values[1],sqrtf(.0052f)));
  CHECK(near(features.values[2],1.14f) && near(features.values[3],.9f));
  CHECK(near(features.values[4],.14f) && near(features.values[5],.01f));
  CHECK(near(features.values[6],2.0f));
  CHECK(features.sampleUs==1480000);
  for(unsigned i=0;i<9;++i) CHECK(!motion.push(1,0,1500000+i*20000,features));
  CHECK(motion.push(1,0,1680000,features)); // 10-sample stride.
  const uint32_t generation=motion.generation();
  CHECK(!motion.push(2,0,1730000,features)); // 50 ms gap invalidates old window.
  CHECK(motion.generation()!=generation);
  for(unsigned i=0;i<23;++i) CHECK(!motion.push(1,0,1750000+i*20000,features));
  CHECK(motion.push(1,0,2210000,features));
  CHECK(!motion.push(NAN,0,2230000,features));
  CHECK(!motion.push(1,0,2230000,features));

  ShockFeatureWindow freefall;
  for(unsigned i=0;i<24;++i) CHECK(!freefall.push(0,0,1000000+i*20000,features));
  CHECK(freefall.push(0,0,1480000,features));
  CHECK(features.values[2]==0 && features.values[4]==1); // 0 g is legitimate free-fall.

  ShockEventLatch latch;
  CHECK(!latch.update(0,1)); CHECK(latch.update(2,1));
  CHECK(!latch.update(2,1)); CHECK(!latch.update(1,1));
  CHECK(latch.update(2,1)); CHECK(latch.update(2,2));
  CHECK(!latch.update(UNKNOWN,2)); CHECK(latch.update(2,2));

  // Smoke the exact friend's generated forests; this is not sklearn parity.
  float box[8]={5.25f,6.5f,70.25f,.05f,5.2f,.1f,0,1.234f};
  int boxClass=coldbox_rf_predict(box,8);
  CHECK(boxClass>=0 && boxClass<=2);
  float still[7]={1,0,1,1,0,0,0};
  CHECK(gateway_shock_predict(still,7)==0);
  float shake[7]={1.5f,.8f,3.0f,.2f,2.0f,1.0f,100.0f};
  CHECK(gateway_shock_predict(shake,7)==2);
  printf("AI features/models: %d checks passed\n", checks);
}
