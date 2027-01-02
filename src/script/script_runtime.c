#include "script/script_runtime.h"

#include <SDL3/SDL.h>
#include <stdio.h>

#include "scene/scene_runtime_internal.h"
#include "script/script_registry.h"

typedef struct
{
    const ScriptClass* type; // NULL : removed ; its data, that it may be using, stays until no callback runs
    void* data;
    int object;              // index in the scene
    int started;
} ScriptInstance;

// Callbacks may add scripts, and remove some : the array may move, but nothing changes place in it while they're
// called (`calling`).
static ScriptInstance* instances;
static int instance_count;
static int instance_capacity;
static int calling;

static uint8_t listens[SCENE_MAX_OBJECTS]; // to its contacts : one of its scripts does

// --- Instances ----------------------------------------------------------------------------------------

static void set_property(int index, const ScriptProperty* property, const ScriptValue* value, char* data)
{
    void* field = data + property->offset;

    switch (property->type)
    {
    case SCRIPT_PROPERTY_FLOAT:
    case SCRIPT_PROPERTY_VEC2:
    case SCRIPT_PROPERTY_VEC3:
    case SCRIPT_PROPERTY_COLOR:
        SDL_memcpy(field, value->number, SDL_min(property->size, sizeof(value->number)));
        break;

    case SCRIPT_PROPERTY_INT:
    case SCRIPT_PROPERTY_BOOL:
    case SCRIPT_PROPERTY_ENUM:
        *(int*)field = (int)SDL_lroundf(value->number[0]);
        break;

    case SCRIPT_PROPERTY_OBJECT:
        *(ObjectId*)field = value->text[0] ? runtime_find_object(value->text, play.scene->objects[index].instance) : 0;
        break;

    default:
        SDL_strlcpy(field, value->text, property->size);
        break;
    }
}

static void set_from_script(int index, const SceneScript* script, const ScriptProperty* property, char* data)
{
    ScriptValue value;

    if (!script_get_value(script, property, &value))
    {
        script_default_value(property, play.settings, &value);
    }

    set_property(index, property, &value, data);
}

static void* add_instance(int index, const SceneScript* script)
{
    const ScriptClass* type = script_find_class(script->name);

    if (!type)
    {
        printf("'%s' has a script that doesn't exist : '%s'.\n", play.scene->objects[index].name, script->name);
        return NULL;
    }

    if (instance_count == instance_capacity)
    {
        int capacity = SDL_max(64, instance_capacity * 2);
        ScriptInstance* grown = SDL_realloc(instances, sizeof(ScriptInstance) * (size_t)capacity);

        if (!grown)
        {
            return NULL;
        }

        instances = grown;
        instance_capacity = capacity;
    }

    void* data = SDL_calloc(1, SDL_max(type->data_size, sizeof(void*)));

    if (!data)
    {
        return NULL;
    }

    for (const ScriptProperty* property = type->properties; property && property->type != SCRIPT_PROPERTY_END; property++)
    {
        set_from_script(index, script, property, data);
    }

    ScriptInstance* instance = &instances[instance_count++];
    instance->type = type;
    instance->data = data;
    instance->object = index;
    instance->started = 0;
    listens[index] |= type->contact != NULL;
    return data;
}

// By its place : callbacks may move the array.
static void remove_instance(int i)
{
    ScriptInstance instance = instances[i];
    instances[i].type = NULL;

    if (instance.started && instance.type->stop)
    {
        calling++;
        instance.type->stop(runtime_object_id(instance.object), instance.data);
        calling--;
    }
}

static void forget_removed(void)
{
    int kept = 0;

    if (calling)
    {
        return;
    }

    for (int i = 0; i < instance_count; i++)
    {
        if (instances[i].type)
        {
            instances[kept++] = instances[i];
        }
        else
        {
            SDL_free(instances[i].data);
        }
    }

    instance_count = kept;
}

void script_runtime_add_object(int index)
{
    const SceneObject* object = &play.scene->objects[index];
    int count = scene_object_script_count(object);
    listens[index] = 0;

    for (int i = 0; i < count; i++)
    {
        if (!object->scripts[i].disabled)
        {
            add_instance(index, &object->scripts[i]);
        }
    }
}

void script_runtime_remove_object(int index)
{
    for (int i = 0; i < instance_count; i++)
    {
        if (instances[i].type && instances[i].object == index)
        {
            remove_instance(i);
        }
    }

    forget_removed();
    listens[index] = 0;
}

void script_runtime_clear(void)
{
    for (int i = 0; i < instance_count; i++)
    {
        if (instances[i].type)
        {
            remove_instance(i);
        }
    }

    forget_removed();
    SDL_free(instances);
    instances = NULL;
    instance_count = instance_capacity = 0;
    SDL_zeroa(listens);
}

// --- Turns --------------------------------------------------------------------------------------------

// Whether an instance has its turn. Those of inactive objects wait, as they are.
static int is_awake(const ScriptInstance* instance)
{
    return instance->type && instance->started && play.scene->objects[instance->object].state == SCENE_OBJECT_ACTIVE;
}

// The ones that starting others adds are started too : there's an end to it, the scene being full.
void script_runtime_start_new(void)
{
    calling++;

    for (int i = 0; i < instance_count; i++)
    {
        ScriptInstance instance = instances[i];

        if (!instance.type || instance.started || play.scene->objects[instance.object].state != SCENE_OBJECT_ACTIVE || play.dying[instance.object])
        {
            continue;
        }

        instances[i].started = 1;

        if (instance.type->start)
        {
            instance.type->start(runtime_object_id(instance.object), instance.data);
        }
    }

    calling--;
    forget_removed();
}

typedef enum
{
    TURN_UPDATE,
    TURN_FIXED_UPDATE,
    TURN_LATE_UPDATE
} Turn;

static void run(Turn turn, float delta_time)
{
    int count = instance_count; // those added meanwhile start first
    calling++;

    for (int i = 0; i < count; i++)
    {
        ScriptInstance instance = instances[i];

        if (!is_awake(&instance))
        {
            continue;
        }

        const ScriptClass* type = instance.type;
        void (*callback)(ObjectId, void*, float) = turn == TURN_UPDATE ? type->update : turn == TURN_FIXED_UPDATE ? type->fixed_update : type->late_update;

        if (callback)
        {
            callback(runtime_object_id(instance.object), instance.data, delta_time);
        }
    }

    calling--;
    forget_removed();
}

void script_runtime_update(float delta_time)
{
    run(TURN_UPDATE, delta_time);
}

void script_runtime_fixed_update(float delta_time)
{
    run(TURN_FIXED_UPDATE, delta_time);
}

void script_runtime_late_update(float delta_time)
{
    run(TURN_LATE_UPDATE, delta_time);
}

static void tell_contact(int index, ObjectId other, const PhysicsContact* contact, float normal_sign)
{
    if (!listens[index])
    {
        return;
    }

    ScriptContact told;
    told.other = other;
    told.begin = contact->begin;
    told.is_trigger = contact->is_trigger;
    told.point = contact->point;
    told.normal = vec3_scale(contact->normal, normal_sign);
    told.speed = contact->speed;

    int count = instance_count;
    calling++;

    for (int i = 0; i < count; i++)
    {
        ScriptInstance instance = instances[i];

        if (instance.object == index && is_awake(&instance) && instance.type->contact)
        {
            instance.type->contact(runtime_object_id(index), instance.data, &told);
        }
    }

    calling--;
}

void script_runtime_contacts(void)
{
    PhysicsContact contact;

    while (physics_next_contact(play.physics, &contact))
    {
        ObjectId ids[2] = { runtime_object_id(contact.objects[0]), runtime_object_id(contact.objects[1]) };
        tell_contact(contact.objects[0], ids[1], &contact, -1.0f);
        tell_contact(contact.objects[1], ids[0], &contact, 1.0f);
    }

    forget_removed();
}

// --- engine->script -----------------------------------------------------------------------------------

static int find_instance(int index, const char* name)
{
    for (int i = 0; i < instance_count; i++)
    {
        if (instances[i].type && instances[i].object == index && SDL_strcmp(instances[i].type->name, name) == 0)
        {
            return i;
        }
    }

    return -1;
}

void script_runtime_apply(int index, const SceneScript* script, const ScriptProperty* property)
{
    int found = play.scene ? find_instance(index, script->name) : -1;

    if (found >= 0)
    {
        set_from_script(index, script, property, instances[found].data);
    }
}

void* script_runtime_data(int index, const char* name)
{
    int found = find_instance(index, name);
    return found >= 0 ? instances[found].data : NULL;
}

void* script_runtime_add(int index, const char* name)
{
    SceneObject* object = &play.scene->objects[index];
    void* data = script_runtime_data(index, name);

    if (data || !script_find_class(name))
    {
        return data;
    }

    SceneScript* script = scene_object_find_script(object, name);

    if (!script)
    {
        script = scene_object_add_script(object, name);
    }

    if (!script)
    {
        printf("'%s' already has %d scripts : '%s' can't be added.\n", object->name, SCENE_MAX_SCRIPTS, name);
        return NULL;
    }

    script->disabled = 0;
    runtime_touch(index); // it's no longer static
    return add_instance(index, script);
}

void script_runtime_remove(int index, const char* name)
{
    SceneObject* object = &play.scene->objects[index];
    int found = find_instance(index, name);

    if (found >= 0)
    {
        remove_instance(found);
        forget_removed();
    }

    for (int i = 0; i < scene_object_script_count(object); i++)
    {
        if (SDL_strcmp(object->scripts[i].name, name) == 0)
        {
            scene_object_remove_script(object, i);
            break;
        }
    }
}

void script_runtime_send(int index, const char* message, void* argument)
{
    int count = instance_count;
    calling++;

    for (int i = 0; i < count; i++)
    {
        ScriptInstance instance = instances[i];

        if ((index < 0 || instance.object == index) && is_awake(&instance) && instance.type->message)
        {
            instance.type->message(runtime_object_id(instance.object), instance.data, message, argument);
        }
    }

    calling--;
    forget_removed();
}
