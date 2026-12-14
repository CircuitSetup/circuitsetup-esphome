"""Run the actual light and protocol adapters against small ESPHome host stubs."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]
STUBS = r"""

#include <cassert>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <optional>
#include <algorithm>
#include <map>
#include <cstring>
#include <new>
#include <utility>
#define ESP_LOGCONFIG(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
using esp_err_t=int;
constexpr int ESP_OK=0, ESP_ERR_INVALID_STATE=1;
const char *esp_err_to_name(int){return "err";}
using gdo_protocol_type_t=int;
enum gdo_light_state_t {GDO_LIGHT_STATE_OFF,GDO_LIGHT_STATE_ON,GDO_LIGHT_STATE_MAX};
enum gdo_lock_state_t {GDO_LOCK_STATE_UNLOCKED,GDO_LOCK_STATE_LOCKED,GDO_LOCK_STATE_MAX};
const char *gdo_light_state_to_string(gdo_light_state_t){return "light";}
const char *gdo_lock_state_to_string(gdo_lock_state_t){return "lock";}
int result=0, commands=0, protocol=-1;
int gdo_light_on(){++commands;return result;} int gdo_light_off(){++commands;return result;}
int gdo_set_protocol(int v){++commands;if(!result)protocol=v;return result;}
namespace esphome {
std::map<std::pair<const void*,size_t>,std::vector<char>> storage;
struct ESPPreferenceObject {const void*key=nullptr;size_t size=0;template<class T> bool load(T*out){auto i=storage.find({key,sizeof(T)});if(i==storage.end())return false;std::memcpy(out,i->second.data(),sizeof(T));return true;} template<class T> bool save(const T*in){auto &v=storage[{key,sizeof(T)}];v.resize(sizeof(T));std::memcpy(v.data(),in,sizeof(T));return true;}};
class Component {public:virtual void setup(){} virtual void dump_config(){} template<class T> ESPPreferenceObject make_entity_preference(){return {this,sizeof(T)};}};
namespace select {class Select {public:std::vector<std::string> options={"auto","security+1.0","security+2.0","security+1.0 with smart panel"}; std::string state;virtual void control(const std::string&){} bool has_index(size_t i){return i<options.size();}std::optional<std::string> at(size_t i){return options[i];}std::optional<size_t> index_of(const std::string&v){for(size_t i=0;i<options.size();++i)if(options[i]==v)return i;return {};}bool has_state(){return !state.empty();}std::string current_option(){return state;}void publish_state(std::string s){state=s;}};}
namespace light {enum class ColorMode{ON_OFF};class LightTraits {public:void set_supported_color_modes(std::initializer_list<ColorMode>){}};struct Values {bool state=false;void set_state(bool v){state=v;}};class LightState {public:Values current_values,remote_values;int publishes=0;void current_values_as_binary(bool*v){*v=current_values.state;}void publish_state(){++publishes;}};class LightOutput {public:virtual LightTraits get_traits(){return {};}virtual void setup_state(LightState*){}virtual void write_state(LightState*){}};}
}
"""
CASES = r"""
class Select : public esphome::secplus_gdo::GDOSelect { public: using GDOSelect::control; };
int main() {
    using namespace esphome;
    using namespace secplus_gdo;
    GDOLight light;
    light::LightState state;
    light.setup_state(&state);
    light.set_state(GDO_LIGHT_STATE_OFF);
    state.current_values.set_state(true); state.remote_values.set_state(true);
    light.write_state(&state);
    assert(!state.current_values.state && !state.remote_values.state);
    light.set_sync_state(true);
    state.current_values.set_state(true); state.remote_values.set_state(true);
    result = ESP_ERR_INVALID_STATE;
    light.write_state(&state);
    assert(!state.current_values.state && !state.remote_values.state);
    result = ESP_OK;
    state.current_values.set_state(true); state.remote_values.set_state(true);
    light.set_state(GDO_LIGHT_STATE_OFF);
    assert(!state.current_values.state && !state.remote_values.state);
    Select select;
    select.set_initial_option("auto"); select.setup();
    select.update_state(2);
    assert(select.current_option() == "auto");
    result = ESP_ERR_INVALID_STATE;
    select.control("security+1.0");
    assert(select.current_option() == "security+1.0");
    result = ESP_OK;
    select.setup(); // Restore the requested preference after the driver restarts.
    assert(protocol == 1 && select.current_option() == "security+1.0");
}
"""
@unittest.skipUnless(shutil.which("g++"), "g++ required")
class EntityTests(unittest.TestCase):
    def test_confirmed_light_and_requested_protocol(self):
        source = STUBS
        for path in ("light/gdo_light.h", "select/gdo_select.h"):
            source += "\n" + "\n".join(line for line in (ROOT / "components/secplus_gdo" / path).read_text().splitlines()
                                          if not line.startswith("#include") and line != "#pragma once")
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / "entities.cpp"
            exe = Path(directory) / "entities"
            cpp.write_text(source + CASES)
            subprocess.run(["g++", "-std=c++17", str(cpp), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
