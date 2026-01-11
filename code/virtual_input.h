#ifndef VIRTUAL_INPUT_H  // 新增这一行
#define VIRTUAL_INPUT_H  // 新增这一行
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/version.h>
#include "ExportFun.h"
// 新增：电源管理相关头文件（解决宏定义和函数声明缺失）
#include <linux/pm.h>
#include <linux/suspend.h>

// 日志宏（调试用，可删除）
#define VTOUCH_DBG(fmt, ...) pr_debug("[VTOUCH] " fmt, ##__VA_ARGS__)
#define VTOUCH_ERR(fmt, ...) pr_err("[VTOUCH] " fmt, ##__VA_ARGS__)

// 核心Slot配置（按你的需求定义）
#define VIRTUAL_SLOT_START 4        // 虚拟Slot起始索引（4-9）
#define VIRTUAL_SLOT_COUNT 6        // 虚拟Slot数量（6个）
#define PHYSICAL_SLOT_MAX 3         // 物理Slot最大索引（0-3，共4个）
#define FAKE_SLOT_COUNT 4           // 对外伪装的Slot数量（4个）
#define REAL_SLOT_COUNT 10          // 实际支持的Slot总数（0-9）
#define TARGET_SLOT_MAX 9           // 最大Slot索引
#define VTOUCH_TRACKING_ID_BASE 40000 // 虚拟Slot专属Tracking ID起始值

// 全局变量（Slot状态管理）
static DEFINE_MUTEX(g_lock);
static struct input_dev *g_touch_input_dev = NULL;
static struct input_mt *g_original_mt = NULL; // 保存原MT结构体
static struct input_mt *g_hijacked_mt = NULL; // 劫持后的MT结构体（扩容后）
static bool g_initialized = false;
static int g_tracking_id = -1;
static int g_virtual_tracking_ids[VIRTUAL_SLOT_COUNT]; // 虚拟Slot Tracking ID管理
// 锁屏状态标记+通知器（修复GKI内核编译错误）
// 锁屏状态标记+通知器（终极修复：适配Android GKI内核标准PM通知器）
static bool g_is_screen_locked = false;

// 正确的PM通知器回调函数（适配内核标准接口）
static int screen_lock_notifier_call(struct notifier_block *nb, unsigned long action, void *data) {
    switch (action) {
        // 解锁后（从休眠恢复）
        case PM_POST_SUSPEND:
            g_is_screen_locked = false;
            VTOUCH_DBG("Screen unlocked - restore virtual touch\n");
            msleep(200);
            // 解锁后恢复扩容MT结构体（仅用于虚拟触摸）
            if (g_touch_input_dev && g_hijacked_mt) {
                g_touch_input_dev->mt = g_hijacked_mt;
            }
            break;
        // 锁屏前（准备休眠）
        case PM_SUSPEND_PREPARE:
            g_is_screen_locked = true;
            VTOUCH_DBG("Screen locked - restore native MT\n");
            // 1. 完全恢复原生MT配置（包括Slot数量、flags）
            if (g_touch_input_dev && g_original_mt) {
                g_touch_input_dev->mt = g_original_mt;
                input_set_abs_params(g_touch_input_dev, ABS_MT_SLOT, 0, g_original_mt->num_slots - 1, 0, 0);
            }
            // 2. 停止所有虚拟触摸，释放Slot 4-9
            for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
                if (g_virtual_tracking_ids[i] != -1) {
                    int slot = VIRTUAL_SLOT_START + i;
                    // 临时开启10个Slot以释放虚拟触摸点
                    if (g_touch_input_dev && g_hijacked_mt) {
                        g_touch_input_dev->mt = g_hijacked_mt;
                        input_mt_slot(g_touch_input_dev, slot);
                        input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, false);
                        input_mt_sync_frame(g_touch_input_dev);
                    }
                    g_virtual_tracking_ids[i] = -1;
                }
            }
            // 3. 恢复原生MT后同步事件
            if (g_touch_input_dev) {
                g_touch_input_dev->mt = g_original_mt;
                input_sync(g_touch_input_dev);
            }
            break;
        default:
            break;
    }
    return NOTIFY_OK;
}

// 正确的PM通知器结构体（内核标准格式，无需优先级字段）
static struct notifier_block screen_lock_notifier = {
    .notifier_call = screen_lock_notifier_call,
};

// 直接使用内核标准函数名，删除宏定义（核心修复！）
// 内核标准函数声明（避免隐式声明报错）
extern int register_pm_notifier(struct notifier_block *nb);
extern int unregister_pm_notifier(struct notifier_block *nb);



// 核心函数：扩容MT结构体（复制原数据+单独分配矩阵，对齐示例严谨性）
static int hijack_init_slots(struct input_dev *dev)
{
    struct input_mt *old_mt = dev->mt;
    struct input_mt *new_mt;
    int size;
    VTOUCH_DBG("进入Slot扩容：设备=%px, 原有MT结构体=%px\n", dev, old_mt);
    if (!dev || !old_mt) {
        VTOUCH_ERR("设备或MT结构体为空！\n");
        return -1;
    }
    // 分配扩容后的MT结构体（10个Slot，0-9）
    size = sizeof(struct input_mt) + REAL_SLOT_COUNT * sizeof(struct input_mt_slot);
    new_mt = kzalloc(size, GFP_KERNEL);
    if (!new_mt) {
        VTOUCH_ERR("扩容内存分配失败！\n");
        return -1;
    }
    // 复制原MT核心数据（保留所有原生标志，不修改）
    new_mt->trkid = old_mt->trkid;
    new_mt->num_slots = old_mt->num_slots; // 初始保留原生Slot数量，虚拟触摸时临时改为REAL_SLOT_COUNT
    new_mt->flags = old_mt->flags; // 关键：保留 INPUT_MT_POINTER，不改动
    new_mt->frame = old_mt->frame;
    // 单独分配red矩阵（避免空指针）
    if (old_mt->red) {
        unsigned int red_size = REAL_SLOT_COUNT * REAL_SLOT_COUNT * sizeof(int);
        new_mt->red = kzalloc(red_size, GFP_KERNEL);
        if (!new_mt->red) {
            VTOUCH_ERR("red矩阵分配失败！\n");
            kfree(new_mt);
            return -ENOMEM;
        }
    }
    // 复制原物理Slot 0-3的数据（不干扰物理触摸）
    memcpy(new_mt->slots, old_mt->slots, FAKE_SLOT_COUNT * sizeof(struct input_mt_slot));
    // 仅保留必要Flag配置（不修改系统手势相关标志）
    new_mt->flags &= ~INPUT_MT_DROP_UNUSED;
    new_mt->flags |= INPUT_MT_DIRECT;
    // 替换MT结构体，不修改系统Slot配置（原生上报不变）
    g_original_mt = old_mt;
    g_hijacked_mt = new_mt;
    dev->mt = new_mt;
    // 保留原生ABS_MT_SLOT配置，不伪装，系统正常识别物理Slot
    input_set_abs_params(dev, ABS_MT_SLOT, 0, old_mt->num_slots - 1, 0, 0);
    VTOUCH_DBG("Slot扩容成功！实际10个（0-9），物理Slot 0-3，虚拟Slot 4-9\n");
    return 0;
}


// 精准统计物理+虚拟Slot数量（物理0-3 + 虚拟4-9，避免重复上报）
static void vtouch_update_global_keys(struct input_dev *dev, bool virtual_is_touching)
{
    if (!dev) return;
    int physical_count = 0;
    // 仅统计物理Slot 0-3（不干扰系统原生逻辑）
    for (int i = 0; i <= PHYSICAL_SLOT_MAX; i++) {
        if (input_mt_get_value(&dev->mt->slots[i], ABS_MT_TRACKING_ID) != -1) {
            physical_count++;
        }
    }
    // 关键：物理触摸时完全使用系统原生上报规则，不修改！
    if (physical_count > 0) {
        return; // 直接返回，不干预物理触摸的BTN_TOUCH等按键上报
    }
    // 仅虚拟触摸时才上报（不影响物理手势）
    int virtual_count = 0;
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (g_virtual_tracking_ids[i] != -1) {
            virtual_count++;
        }
    }
    input_report_key(dev, BTN_TOUCH, virtual_count > 0);
    if (virtual_count == 0) {
        input_report_key(dev, BTN_TOOL_FINGER, 0);
        input_report_key(dev, BTN_TOOL_DOUBLETAP, 0);
        input_report_key(dev, BTN_TOOL_TRIPLETAP, 0);
    } else if (virtual_count == 1) {
        input_report_key(dev, BTN_TOOL_FINGER, 1);
        input_report_key(dev, BTN_TOOL_DOUBLETAP, 0);
        input_report_key(dev, BTN_TOOL_TRIPLETAP, 0);
    } else if (virtual_count == 2) {
        input_report_key(dev, BTN_TOOL_FINGER, 0);
        input_report_key(dev, BTN_TOOL_DOUBLETAP, 1);
        input_report_key(dev, BTN_TOOL_TRIPLETAP, 0);
    } else {
        input_report_key(dev, BTN_TOOL_FINGER, 0);
        input_report_key(dev, BTN_TOOL_DOUBLETAP, 0);
        input_report_key(dev, BTN_TOOL_TRIPLETAP, 1);
    }
}


// 单Slot操作兼容函数（对齐示例旧接口，可选使用）
static void vtouch_send_report(int x, int y, bool is_touching)
{
    if (!g_touch_input_dev) return;

    // 临时开启10个Slot
    g_touch_input_dev->mt->num_slots = REAL_SLOT_COUNT;
    input_mt_slot(g_touch_input_dev, TARGET_SLOT_MAX);
    input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, is_touching);

    if (is_touching) {
        input_report_abs(g_touch_input_dev, ABS_MT_POSITION_X, x);
        input_report_abs(g_touch_input_dev, ABS_MT_POSITION_Y, y);
        if (test_bit(ABS_MT_TOUCH_MAJOR, g_touch_input_dev->absbit))
            input_report_abs(g_touch_input_dev, ABS_MT_TOUCH_MAJOR, 10);
        if (test_bit(ABS_MT_WIDTH_MAJOR, g_touch_input_dev->absbit))
            input_report_abs(g_touch_input_dev, ABS_MT_WIDTH_MAJOR, 10);
        if (test_bit(ABS_MT_PRESSURE, g_touch_input_dev->absbit))
            input_report_abs(g_touch_input_dev, ABS_MT_PRESSURE, 60);
    }

    input_mt_sync_frame(g_touch_input_dev);
    g_touch_input_dev->mt->num_slots = FAKE_SLOT_COUNT; // 恢复伪装4个Slot
    vtouch_update_global_keys(g_touch_input_dev, is_touching);
    input_sync(g_touch_input_dev);
}

// 虚拟Slot索引转换（强化范围校验，仅允许4-9）
static int get_virtual_slot_idx(int slot)
{
    if (slot < VIRTUAL_SLOT_START || slot > TARGET_SLOT_MAX) {
        VTOUCH_ERR("Slot=%d 超出虚拟Slot范围（仅支持4-9）！\n", slot);
        return -1;
    }
    return slot - VIRTUAL_SLOT_START;
}

// 按下指定虚拟Slot（4-9）：临时开启10个Slot，用完恢复伪装
void v_touch_down_slot(int slot, int x, int y)
{
    mutex_lock(&g_lock);
    // 锁屏时禁止虚拟触摸操作（新增）
if (g_is_screen_locked) {
    VTOUCH_DBG("Screen locked - skip virtual touch\n");
    goto cleanup;
}
    VTOUCH_DBG("进入down_slot：slot=%d, x=%d, y=%d, 初始化=%d\n", slot, x, y, g_initialized);

    if (!g_initialized || !g_touch_input_dev || !g_touch_input_dev->mt) {
        VTOUCH_ERR("驱动未就绪或设备异常！\n");
        goto cleanup;
    }

    int idx = get_virtual_slot_idx(slot);
    if (idx < 0 || idx >= VIRTUAL_SLOT_COUNT) {
        VTOUCH_ERR("虚拟下标越界：idx=%d\n", idx);
        goto cleanup;
    }

    // 分配虚拟Slot专属Tracking ID
    if (g_virtual_tracking_ids[idx] == -1) {
        g_virtual_tracking_ids[idx] = VTOUCH_TRACKING_ID_BASE + idx;
        VTOUCH_DBG("分配Tracking ID：%d\n", g_virtual_tracking_ids[idx]);
    }

    // 临时开启10个Slot（允许操作虚拟Slot 4-9）
    g_touch_input_dev->mt->num_slots = REAL_SLOT_COUNT;
    input_mt_slot(g_touch_input_dev, slot);
    input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, true);

    // 上报触摸位置和属性
    input_report_abs(g_touch_input_dev, ABS_MT_POSITION_X, x);
    input_report_abs(g_touch_input_dev, ABS_MT_POSITION_Y, y);
    if (test_bit(ABS_MT_TOUCH_MAJOR, g_touch_input_dev->absbit))
        input_report_abs(g_touch_input_dev, ABS_MT_TOUCH_MAJOR, 10);
    if (test_bit(ABS_MT_WIDTH_MAJOR, g_touch_input_dev->absbit))
        input_report_abs(g_touch_input_dev, ABS_MT_WIDTH_MAJOR, 10);
    if (test_bit(ABS_MT_PRESSURE, g_touch_input_dev->absbit))
        input_report_abs(g_touch_input_dev, ABS_MT_PRESSURE, 60);

    input_mt_sync_frame(g_touch_input_dev);
    g_touch_input_dev->mt->num_slots = FAKE_SLOT_COUNT; // 恢复伪装4个Slot
    vtouch_update_global_keys(g_touch_input_dev, true);
    input_sync(g_touch_input_dev);

    VTOUCH_DBG("down_slot执行成功：slot=%d\n", slot);
cleanup:
    mutex_unlock(&g_lock);
}

// 移动指定虚拟Slot（4-9）：临时开启10个Slot，用完恢复伪装
void v_touch_move_slot(int slot, int x, int y)
{
    mutex_lock(&g_lock);
    // 锁屏时禁止虚拟触摸操作（新增）
if (g_is_screen_locked) {
    VTOUCH_DBG("Screen locked - skip virtual touch\n");
    goto cleanup;
}
    VTOUCH_DBG("进入move_slot：slot=%d, x=%d, y=%d\n", slot, x, y);

    if (!g_initialized || !g_touch_input_dev || !g_touch_input_dev->mt) {
        VTOUCH_ERR("驱动未就绪或设备异常！\n");
        goto cleanup;
    }

    int idx = get_virtual_slot_idx(slot);
    if (idx < 0 || idx >= VIRTUAL_SLOT_COUNT || g_virtual_tracking_ids[idx] == -1) {
        VTOUCH_ERR("Slot未占用或越界！\n");
        goto cleanup;
    }

    // 临时开启10个Slot
    g_touch_input_dev->mt->num_slots = REAL_SLOT_COUNT;
    input_mt_slot(g_touch_input_dev, slot);
    input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, true);

    // 上报移动后的位置
    input_report_abs(g_touch_input_dev, ABS_MT_POSITION_X, x);
    input_report_abs(g_touch_input_dev, ABS_MT_POSITION_Y, y);
    input_mt_sync_frame(g_touch_input_dev);

    g_touch_input_dev->mt->num_slots = FAKE_SLOT_COUNT; // 恢复伪装4个Slot
    input_sync(g_touch_input_dev);

    VTOUCH_DBG("move_slot执行成功：slot=%d\n", slot);
cleanup:
    mutex_unlock(&g_lock);
}

// 抬起指定虚拟Slot（4-9）：临时开启10个Slot，用完恢复伪装
void v_touch_up_slot(int slot)
{
    mutex_lock(&g_lock);
    // 锁屏时禁止虚拟触摸操作（新增）
if (g_is_screen_locked) {
    VTOUCH_DBG("Screen locked - skip virtual touch\n");
    goto cleanup;
}
    VTOUCH_DBG("进入up_slot：slot=%d\n", slot);

    if (!g_initialized || !g_touch_input_dev || !g_touch_input_dev->mt) {
        VTOUCH_ERR("驱动未就绪或设备异常！\n");
        goto cleanup;
    }

    int idx = get_virtual_slot_idx(slot);
    if (idx < 0 || idx >= VIRTUAL_SLOT_COUNT || g_virtual_tracking_ids[idx] == -1) {
        VTOUCH_ERR("Slot未占用或越界！\n");
        goto cleanup;
    }

    // 临时开启10个Slot
    g_touch_input_dev->mt->num_slots = REAL_SLOT_COUNT;
    input_mt_slot(g_touch_input_dev, slot);
    input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, false);
    input_mt_sync_frame(g_touch_input_dev);

    g_touch_input_dev->mt->num_slots = FAKE_SLOT_COUNT; // 恢复伪装4个Slot
    g_virtual_tracking_ids[idx] = -1; // 释放Tracking ID
    vtouch_update_global_keys(g_touch_input_dev, false);
    input_sync(g_touch_input_dev);

    VTOUCH_DBG("up_slot执行成功：slot=%d\n", slot);
cleanup:
    mutex_unlock(&g_lock);
}

// 匹配物理触摸设备（复用示例逻辑，确保劫持目标正确）
static int _match_physical_touchscreen(struct device *dev, void *data)
{
    struct input_dev *input_dev = to_input_dev(dev);
    struct input_dev **result = data;

    if (test_bit(EV_ABS, input_dev->evbit) &&
        test_bit(ABS_MT_SLOT, input_dev->absbit) &&
        input_dev->mt &&
        test_bit(BTN_TOUCH, input_dev->keybit)) {
        *result = input_dev;
        return 1;
    }
    return 0;
}

// 触摸驱动初始化（初始化虚拟Slot状态，对齐示例）
int v_touch_init(int *max_x, int *max_y)
{
    struct input_dev *found_dev = NULL;
    struct class *input_class = NULL;
    int ret = 0;

    VTOUCH_DBG("开始初始化触摸驱动\n");
    if (!max_x || !max_y) {
        VTOUCH_ERR("max_x/max_y为空指针！\n");
        return -EINVAL;
    }

    mutex_lock(&g_lock);
    if (g_initialized) {
        *max_x = g_touch_input_dev->absinfo[ABS_MT_POSITION_X].maximum;
        *max_y = g_touch_input_dev->absinfo[ABS_MT_POSITION_Y].maximum;
        VTOUCH_DBG("已初始化，屏幕尺寸：%dx%d\n", *max_x, *max_y);
        // 注册锁屏通知器（新增）
register_pm_notifier(&screen_lock_notifier);
        mutex_unlock(&g_lock);
        return 0;
    }

    // 初始化虚拟Slot Tracking ID（全部设为-1，标记未占用）
    memset(g_virtual_tracking_ids, -1, sizeof(g_virtual_tracking_ids));

    // 查找input类（获取物理触摸设备）
    input_class = (struct class *)generic_kallsyms_lookup_name("input_class");
    VTOUCH_DBG("input_class地址：%px\n", input_class);
    if (!input_class) {
        VTOUCH_ERR("未找到input_class！\n");
        ret = -EFAULT;
        goto cleanup;
    }

    // 遍历查找物理触摸设备
    class_for_each_device(input_class, NULL, &found_dev, _match_physical_touchscreen);
    VTOUCH_DBG("物理设备查找结果：%px\n", found_dev);
    if (!found_dev) {
        VTOUCH_ERR("未找到物理触摸设备！\n");
        ret = -ENODEV;
        goto cleanup;
    }

    // 劫持物理设备的MT结构体
    get_device(&found_dev->dev);
    g_touch_input_dev = found_dev;
    VTOUCH_DBG("找到物理触摸设备：%s\n", found_dev->name ? found_dev->name : "Unknown");

    if (hijack_init_slots(g_touch_input_dev) != 0) {
        VTOUCH_ERR("MT结构体扩容劫持失败！\n");
        ret = -ENOMEM;
        put_device(&g_touch_input_dev->dev);
        goto cleanup;
    }

    // 获取屏幕尺寸并标记初始化完成
*max_x = g_touch_input_dev->absinfo[ABS_MT_POSITION_X].maximum;
*max_y = g_touch_input_dev->absinfo[ABS_MT_POSITION_Y].maximum;
g_initialized = true;
register_pm_notifier(&screen_lock_notifier); // 移到这里！
VTOUCH_DBG("驱动初始化完成：屏幕尺寸%dx%d...\n", *max_x, *max_y);
mutex_unlock(&g_lock);
return 0;


cleanup:
    mutex_unlock(&g_lock);
    VTOUCH_ERR("初始化失败，错误码：%d\n", ret);
    return ret;
}

// 触摸驱动销毁（恢复原MT结构体，释放所有资源，避免泄漏）
void v_touch_destroy(void)
{
    mutex_lock(&g_lock);
    if (!g_initialized) {
        goto cleanup;
    }

    // 1. 释放所有虚拟Slot（4-9）
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (g_virtual_tracking_ids[i] != -1) {
            int slot = VIRTUAL_SLOT_START + i;
            g_touch_input_dev->mt->num_slots = REAL_SLOT_COUNT;
            input_mt_slot(g_touch_input_dev, slot);
            input_mt_report_slot_state(g_touch_input_dev, MT_TOOL_FINGER, false);
            input_mt_sync_frame(g_touch_input_dev);
            g_virtual_tracking_ids[i] = -1;
            VTOUCH_DBG("释放虚拟Slot：%d\n", slot);
        }
    }
    g_touch_input_dev->mt->num_slots = FAKE_SLOT_COUNT;

    // 2. 恢复原MT结构体（对齐示例，避免资源泄漏）
    if (g_touch_input_dev && g_original_mt) {
        g_touch_input_dev->mt = g_original_mt;
        input_set_abs_params(g_touch_input_dev, ABS_MT_SLOT, 0, g_original_mt->num_slots - 1, 0, 0);
    }

    // 3. 释放劫持的MT资源
    if (g_hijacked_mt) {
        if (g_hijacked_mt->red) {
            kfree(g_hijacked_mt->red);
            g_hijacked_mt->red = NULL;
        }
        kfree(g_hijacked_mt);
        g_hijacked_mt = NULL;
    }

    // 4. 释放物理设备引用
    if (g_touch_input_dev) {
        put_device(&g_touch_input_dev->dev);
        g_touch_input_dev = NULL;
    }

    // 5. 重置全局状态
    g_initialized = false;
    g_tracking_id = -1;
    memset(g_virtual_tracking_ids, -1, sizeof(g_virtual_tracking_ids));

    // ========== 新增：注销锁屏通知器 ==========
    unregister_pm_notifier(&screen_lock_notifier);
    // ==========================================

    VTOUCH_DBG("驱动销毁完成！所有资源已释放\n");
cleanup:
    mutex_unlock(&g_lock);
}


// 单Slot兼容接口（保留示例旧接口，可选使用）
void v_touch_down(int x, int y)
{
    mutex_lock(&g_lock);
    if (!g_initialized)
        goto cleanup;

    if (g_tracking_id == -1) {
        g_tracking_id = VTOUCH_TRACKING_ID_BASE;
        vtouch_send_report(x, y, true);
    }
cleanup:
    mutex_unlock(&g_lock);
}

void v_touch_move(int x, int y)
{
    mutex_lock(&g_lock);
    if (!g_initialized || g_tracking_id == -1)
        goto cleanup;

    vtouch_send_report(x, y, true);
cleanup:
    mutex_unlock(&g_lock);
}

void v_touch_up(void)
{
    mutex_lock(&g_lock);
    if (!g_initialized || g_tracking_id == -1)
        goto cleanup;

    g_tracking_id = -1;
    vtouch_send_report(0, 0, false);
cleanup:
    mutex_unlock(&g_lock);
}

// 导出接口声明（供驱动模块调用）
EXPORT_SYMBOL(v_touch_init);
EXPORT_SYMBOL(v_touch_destroy);
EXPORT_SYMBOL(v_touch_down);
EXPORT_SYMBOL(v_touch_move);
EXPORT_SYMBOL(v_touch_up);
EXPORT_SYMBOL(v_touch_down_slot);
EXPORT_SYMBOL(v_touch_move_slot);
EXPORT_SYMBOL(v_touch_up_slot);

#endif // VIRTUAL_INPUT_H