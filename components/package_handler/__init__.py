import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_LAMBDA, CONF_NAME

DEPENDENCIES = ["package_manager"]
MULTI_CONF = True

package_manager_ns = cg.esphome_ns.namespace("package_manager")
Handler = package_manager_ns.class_("Handler")

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(Handler),
        cv.Required(CONF_NAME): cv.All(cv.string_strict, cv.Length(min=1, max=63)),
        cv.Required(CONF_LAMBDA): cv.returning_lambda,
    }
)


async def to_code(config):
    fn = await cg.process_lambda(
        config[CONF_LAMBDA], [(cg.std_string, "text"), (cg.int_, "number")], capture="", return_type=cg.bool_
    )
    var = cg.new_Pvariable(config[CONF_ID], config[CONF_NAME], fn)
    cg.add(package_manager_ns.register_handler(var))
