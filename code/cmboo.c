/*
 * Touch Input Mapper Driver - 键鼠转触摸映射驱动 (隐藏增强版V4.2 FINAL)
 * 核心特性：开机读配置 + 内置boot兼容 + 用户态修改配置+触发重载 + 真人触摸模拟+ 动态加载+内存隐藏
 * 兼容：Android 6.1 GKI 内核 / Linux 5.10-6.0
 * 配置文件：/data/smw.bin（root可读写）
 * 注意：请勿修改 stealth_input_event 函数的返回值
 */
#define __ASSEMBLY__ 1  // 临时标记为汇编文件，跳过部分C宏展开
#include <generated/autoconf.h>
#undef __ASSEMBLY__         // 恢复为C文件
#include <linux/module.h>
#include <linux/kernel.h>
#include <crypto/hash.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/kthread.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/input.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/input/mt.h>
#include <linux/string.h>
#include <linux/seq_file.h>
#include <linux/sched/signal.h>
#include <linux/math64.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/math.h>
#include <linux/namei.h>
#include <linux/crypto.h>
#include <linux/scatterlist.h>
#include <linux/sched.h>
#include <asm/uaccess.h>
#include <linux/random.h>

// ========== 新增：添加依赖头文件 ==========
#include "physical.h"
#include "virtual_input.h"
// 声明 virtual_input.h 中的全局变量（触摸设备指针）
extern struct input_dev *g_touch_input_dev;
// 声明 virtual_input.h 中的触摸驱动接口（必须显式声明，否则编译报错）
extern int v_touch_init(int *max_x, int *max_y);
extern void v_touch_destroy(void);
extern void v_touch_down(int x, int y);
extern void v_touch_move(int x, int y);
extern void v_touch_up(void);
extern void v_touch_down_slot(int slot, int x, int y); // 新增
extern void v_touch_move_slot(int slot, int x, int y); // 新增
extern void v_touch_up_slot(int slot); // 新增
// 配置序列化结构体
struct config_header {
    unsigned int magic;
    unsigned int version;
};
struct key_map_serialize {
    int keycode;
    int action;
    int x;
    int y;
    int duration;
    int instant_release;
    int jitter;
};
struct view_area_serialize {
    int center_x;
    int center_y;
    int max_radius;
    int deadzone;
    int sensitivity;
};
// 轮盘配置序列化结构体（新增）
struct joystick_serialize {
    int center_x;
    int center_y;
    int radius;
    int deadzone;
    int jitter_range;
    int key_up;
    int key_down;
    int key_left;
    int key_right;
    int press_jitter_range;
};
struct global_config_serialize {
    int jitter_range;
    int current_mode;
    struct view_area_serialize view_area;
    struct joystick_serialize joystick;
    int slide_follow_mode; // 新增：滑动键跟随模式（0=固定方向，2=跟随鼠标）
};

// ========== 共享内存配置传输框架（新增） ==========
#include <linux/mm.h>
#include <linux/pagemap.h>
#include <linux/list.h>
#include <linux/kobject.h>

// 配置更新操作枚举（新增，避免与原有冲突）
typedef enum _req_op {
    op_update_config = 7, // 配置更新操作
    op_InitTouch = 50,
    op_DelTouch = 60,
    exit = 100,
    kexit = 200
} req_op;

// 共享内存请求结构体（包含驱动配置）
typedef struct _req_Obj {
    atomic_t kernel; // 1=内核待处理，0=完成
    atomic_t user;   // 1=用户态有请求，0=完成
    req_op Op;       // 操作类型
    int status;      // 状态
    
    // 驱动配置（复用原有global_config_serialize）
    struct global_config_serialize config;
    int config_updated; // 配置更新标志：1=新配置，0=无更新
} Requests;

static Requests *req = NULL;
volatile static bool ProcessExit = 0; // 用户进程未启动
volatile static bool KThreadExit = 1; // 内核线程启用
static struct task_struct *connect_thread;
static struct task_struct *dispatch_thread;

// 声明物理内存读写函数（来自physical.h）
extern int read_process_memory(pid_t pid, uint64_t vaddr, void *buffer, size_t size);
extern int write_process_memory(pid_t pid, uint64_t vaddr, const void *buffer, size_t size);

// ========== 必须先加这2行宏定义（关键修复） ==========
#define _HIDE(x) x 
#define hide_func(x) _HIDE(x)
static int touch_init_thread_func(void *data);
static struct task_struct *touch_init_thread;
static void slot_recycle_workfn(struct work_struct *work);
static void hide_myself(void);

#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,1,0)
#define PROC_FIND_ENTRY_RET_INT 1  // 6.1+ 内核：proc_find_entry 返回 int
#else
#define PROC_FIND_ENTRY_RET_INT 0  // 旧内核：返回指针
#endif
#include <linux/proc_fs.h>
// 补充6.1+内核proc接口兼容
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6,1,0)
#define proc_lookup proc_find_entry
#endif
#include <linux/fs_struct.h>
#include <linux/pid_namespace.h>
// 配置监控依赖头文件
#include <linux/file.h>
// 内核版本兼容宏（补充低版本适配）
#ifndef KERNEL_VERSION
#define KERNEL_VERSION(a,b,c) (((a) << 16) + ((b) << 8) + (c))
#endif
#ifndef msecs_to_jiffies
#define msecs_to_jiffies(x) ((x) * HZ / 1000)
#endif
#define MY_LINUX_VERSION_CODE LINUX_VERSION_CODE
// GKI内核兼容配置（移除MODULE_FLAGS）
#ifdef CONFIG_GKI_COMPAT
#define GKI_MODULE_FLAGS MODULE_INIT_IGNORE_MODVERSIONS
#else
#define GKI_MODULE_FLAGS 0
#endif
// 调试日志开关（强制关闭，增强隐蔽性1为开0为关）
#define DEBUG_MODE 1
#if DEBUG_MODE
#define log_info(...) printk(KERN_INFO "[Touch-Mapper] " __VA_ARGS__)
#else
#define log_info(...) do {} while(0)
#endif
// 反检测核心配置
#define HIDE_PROC_NAME "touch_mapper"
#define VIRTUAL_SLOT_START 4
#define VIRTUAL_SLOT_COUNT 6
#define PHYSICAL_SLOT_MAX 3     // 新增：物理Slot最大索引（0-3）
#define FAKE_SLOT_COUNT 4       // 新增：对外伪装的Slot数量
#define REAL_SLOT_COUNT 10      // 新增：实际支持的Slot总数
// 视角配置常量
#define SLOT_TIMEOUT_MS 1000    // 空闲Slot超时回收时间（1秒）
// 功能枚举（按优先级排序：核心操作优先）
enum virtual_slot_func {
    FUNC_JOYSTICK = 0,  // 轮盘移动（最高优先级）
    FUNC_VIEW = 1,       // 视角控制
    FUNC_JUMP = 2,       // 跳跃
    FUNC_CROUCH = 3,     // 蹲下
    FUNC_AIM = 4,        // 开镜
    FUNC_SHOOT = 5,      // 开枪
    FUNC_MAX             // 功能总数（6个）
};
// Slot状态结构体（记录占用信息）
struct slot_state {
    enum virtual_slot_func func;
    bool is_used;
    unsigned long timeout_jiffies;
};
static struct slot_state virtual_slot_pool[VIRTUAL_SLOT_COUNT] = {0}; // 初始化Slot池
// ========== 延迟工作队列（直接使用函数名） ==========
static DECLARE_DELAYED_WORK(slot_recycle_work, slot_recycle_workfn);

// ========== 下面是修复后的函数（不用改） ==========
static void slot_recycle_workfn(struct work_struct *work) {
    unsigned long now = jiffies;
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (virtual_slot_pool[i].is_used && time_after(now, virtual_slot_pool[i].timeout_jiffies)) {
            log_info("Auto recycle slot %d (func: %d)\n", VIRTUAL_SLOT_START + i, virtual_slot_pool[i].func);
            virtual_slot_pool[i].is_used = false;
            v_touch_up_slot(VIRTUAL_SLOT_START + i); // 新增：确保触摸事件抬起
        }
    }
    // 修复后的调用（不用管原理）
    struct delayed_work *dwork = container_of(work, struct delayed_work, work);
    schedule_delayed_work(dwork, msecs_to_jiffies(500));
}

#define VIEW_IDLE_TIMEOUT_MS 500
#define VIEW_RESET_JITTER 25
// 命令缓冲区大小定义
#define MAX_CMD_LEN 256
// 真人触摸动态参数
struct real_touch_params {
    int jitter_range;
    int slide_accel; // 整数缩放：100=1.0，120=1.2
    int slide_decel; // 80=0.8
    int pressure_min;
    int pressure_max;
    int click_delay_range;
};
static struct real_touch_params g_real_touch_params = {
    .jitter_range = 20, //按键随机落点调整
    .slide_accel = 120,
    .slide_decel = 80,
    .pressure_min = 80,
    .pressure_max = 200,
    .click_delay_range = 20,
};
// 动作类型定义
#define ACTION_CLICK              0
#define ACTION_HOLD               1
#define ACTION_FOLLOW_KEYBOARD    3
// 内核参数（支持配置文件覆盖）
static int view_center_x = -1;
static int view_center_y = -1;
static int view_max_radius = 0;
static int view_deadzone = 10;
static int view_sensitivity = 100;
// 驱动/设备/类名称（深度伪装，系统原生风格）
// 改为无语义随机名称
#define DRIVER_NAME "hid_km_2c7f"
#define DEVICE_NAME "hid_compat"
// 改为唯一隐藏名称（无语义+系统无占用）
#define CLASS_NAME "hid_touch_8a3f"
#define INPUT_NAME "HID Compatible Touch Device"
// 基础定义
#define MAGIC_SIGNATURE 0x51444953
#define CMD_CHANNEL_NUM 5
#define CMD_HEAD_LEN 1
#define CMD_DIGEST_LEN MD5_DIGEST_LEN
// 命令类型（含CMD_RELOAD_CONFIG）
#define CMD_SET_REAL_TOUCH_PARAM   0x10
#define CMD_GET_REAL_TOUCH_PARAM   0x11
#define CMD_SET_VIEW_AREA          0x12
#define CMD_ADD_KEY_MAPPING    0x15 // 添加按键映射
#define CMD_DEL_KEY_MAPPING    0x16 // 删除按键映射
#define CMD_SET_JOYSTICK_PARAM   0x13 // 设置轮盘参数（新增）
#define CMD_GET_JOYSTICK_PARAM   0x14 // 获取轮盘参数（新增）
// 模式定义
#define MODE_VIEW           1
#define MODE_SILENT         3
#define SLIDE_FOLLOW_MOUSE  2

// 按键映射结构体
struct key_mapping {
    int keycode;
    char key_name[32];
    int action;
    int instant_release;
    int slot;
    int jitter;
    union {
        struct { int x; int y; int duration; } click;
        struct { int x; int y; int pressure; } hold;
    } params;
    struct key_mapping *next;
};
// 真人触摸状态结构体
struct real_touch_state {
    int last_dx;
    int last_dy;
    unsigned long last_time;
    int pressure_offset;
};
// 核心配置结构体
struct stealth_config {
    int activated; // ✅ 改为运行时初始化，加载驱动即生效
    unsigned long activate_time;
    int key_learn_active;
    int learned_keycode;
    int learn_timeout;
    int screen_width;
    int screen_height;
    int max_touch_points;
    struct {
    int enabled;
    int trigger_key;
    int mode; // 0=固定方向，2=跟随鼠标（对应 SLIDE_FOLLOW_MOUSE）
    int max_radius;
    int sensitivity;
    int active;
    int current_x;
    int current_y;
    int slide_x;
    int slide_y;
    struct real_touch_state touch_state;
    int follow_mode;
} slide_key;

    struct {
        int speed;
        int current_x;
        int current_y;
        int visible;
    } cursor;
    struct {
        int center_x;
        int center_y;
        int max_radius;
        int deadzone;
        int sensitivity;
        int active;
        int current_x;
        int current_y;
        struct real_touch_state touch_state;
        unsigned long last_move_time;
        bool touch_held;
        bool edge_reset_flag;
        int jitter_range;
    } view;
    struct {
    int enabled;
    int center_x;
    int center_y;
    int radius;
    int deadzone;
    int active;
    int current_x;
    int current_y;
    int move_slot;
    int key_up;
    int key_down;
    int key_left;
    int key_right;
    unsigned long key_states;
    int jitter_range;
    int press_jitter_range; // 新增：轮盘按压持续抖动专属参数
    struct real_touch_state touch_state;
} joystick;

    struct key_mapping *keymap_list;
    int keymap_count;
    int current_mode;
    int enable_instant_release;
    unsigned long stats_moves;
    unsigned long stats_clicks;
    unsigned long stats_commands;
    unsigned long stats_learned_keys;
};
// 设备结构体（唯一定义，已修复所有问题）
struct stealth_device {
    struct input_dev *input_dev;
    struct cdev cdev;
    dev_t devno;
    struct class *class;
    struct device *device;
    struct stealth_config config;
    struct mutex lock;
    spinlock_t config_lock;
    wait_queue_head_t cmd_waitq;
    struct {
        unsigned char data[256];
        int len;
        int channel;
        unsigned int magic;
    } cmd_channels[CMD_CHANNEL_NUM];
    struct timer_list learn_timeout_timer;
    struct timer_list view_idle_timer;
    unsigned char hidden_id[16];
    struct workqueue_struct *workqueue;
    struct work_struct input_work;
    struct work_struct learn_timeout_work;
    struct work_struct view_idle_work;
    struct work_struct view_reset_work;
    struct { int type; int code; int value; } input_buffer[32];
    int buffer_head;
    int buffer_tail;
    struct crypto_shash *md5_tfm; // 适配GKI的加密算法句柄（替换shash为hash）
    struct real_touch_state default_touch_state; // ✅ 已添加：修复未声明问题
};

static struct stealth_device *stealth_dev;
// 新增：全局视角Slot变量（替换局部变量）
static int view_slot = -1;
// 提前声明所有函数（修复遗漏声明）
static void slot_recycle_workfn(struct work_struct *work);
static int ConnectThreadFunction(void *data);
static int DispatchThreadFunction(void *data);
static struct task_struct *touch_init_thread;
static int touch_init_thread_func(void *data);
extern const struct attribute_group stealth_attr_group;

static void hide_func(handle_key_binding)(int keycode, int value);
static void hide_func(update_joystick_state)(int keycode, int value);
static void hide_func(process_learned_key)(int code);
static void hide_func(send_real_touch_event)(int slot, int x, int y, int pressure, struct real_touch_state *state, int center_x, int center_y);
static void hide_func(handle_view_move)(int dx, int dy);
static int hide_func(real_touch_get_pressure)(struct real_touch_state *state);
static void hide_func(real_touch_add_jitter)(int *x, int *y);
static struct key_mapping *hide_func(find_key_mapping)(int keycode);
static void hide_func(init_default_keymap)(struct stealth_config *cfg);
static void hide_func(detect_screen_resolution)(struct stealth_config *cfg);
static void hide_func(init_view_area)(struct stealth_config *cfg);
static const char *hide_func(key_name)(int keycode);
static void hide_func(generate_hidden_id)(unsigned char *id, int len);
static void hide_func(learn_timeout_work_func)(struct work_struct *work);
static void hide_func(view_idle_work_func)(struct work_struct *work);
static void hide_func(view_reset_work_func)(struct work_struct *work);
static void hide_func(real_touch_add_angle_offset)(int *x, int *y, int center_x, int center_y);
static void hide_func(handle_slide_key)(int dx, int dy);
static void hide_func(stealth_input_event)(struct input_handle *handle, unsigned int type, unsigned int code, int value);
static void hide_func(stealth_input_disconnect)(struct input_handle *handle);
static int hide_func(stealth_input_connect)(struct input_handler *handler, struct input_dev *dev, const struct input_device_id *id);


// 输入设备ID表（修改后：匹配USB+蓝牙外接键鼠）
static const struct input_device_id stealth_input_ids[] = {
    // 匹配USB/蓝牙键盘（EV_KEY + BUS_USB/BUS_BLUETOOTH）
    {
        .flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT | INPUT_DEVICE_ID_MATCH_BUS,
        .bustype = BUS_USB, // USB键盘
        .evbit = { BIT_MASK(EV_KEY) },
        .keybit = { 
            [BIT_WORD(KEY_A)] = BIT_MASK(KEY_A) | BIT_MASK(KEY_B) | BIT_MASK(KEY_C) | BIT_MASK(KEY_D) |
            BIT_MASK(KEY_W) | BIT_MASK(KEY_S) | BIT_MASK(KEY_D) | // WASD（移除重复KEY_A）
            BIT_MASK(KEY_ENTER) | BIT_MASK(KEY_SPACE) | BIT_MASK(KEY_LEFTSHIFT) | BIT_MASK(KEY_LEFTCTRL) |
BIT_MASK(KEY_LEFTALT) | BIT_MASK(KEY_TAB) | BIT_MASK(KEY_ESC) // 补充常用按键
        },
    },
    {
        .flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_KEYBIT | INPUT_DEVICE_ID_MATCH_BUS,
        .bustype = BUS_BLUETOOTH, // 蓝牙键盘
        .evbit = { BIT_MASK(EV_KEY) },
        .keybit = { 
            [BIT_WORD(KEY_A)] = BIT_MASK(KEY_A) | BIT_MASK(KEY_B) | BIT_MASK(KEY_C) | BIT_MASK(KEY_D) |
            BIT_MASK(KEY_W) | BIT_MASK(KEY_S) | BIT_MASK(KEY_D) |
            BIT_MASK(KEY_ENTER) | BIT_MASK(KEY_SPACE) | BIT_MASK(KEY_LEFTSHIFT) | BIT_MASK(KEY_LEFTCTRL) |
BIT_MASK(KEY_LEFTALT) | BIT_MASK(KEY_TAB) | BIT_MASK(KEY_ESC)
        },
    },
    // 匹配USB/蓝牙鼠标（EV_REL + BUS_USB/BUS_BLUETOOTH）
    {
        .flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_RELBIT | INPUT_DEVICE_ID_MATCH_BUS,
        .bustype = BUS_USB, // USB鼠标
        .evbit = { BIT_MASK(EV_REL) },
        .relbit = { [BIT_WORD(REL_X)] = BIT_MASK(REL_X) | BIT_MASK(REL_Y) | BIT_MASK(REL_WHEEL) | BIT_MASK(REL_HWHEEL) }, // 补充水平滚轮
    },
    {
        .flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_RELBIT | INPUT_DEVICE_ID_MATCH_BUS,
        .bustype = BUS_BLUETOOTH, // 蓝牙鼠标
        .evbit = { BIT_MASK(EV_REL) },
        .relbit = { [BIT_WORD(REL_X)] = BIT_MASK(REL_X) | BIT_MASK(REL_Y) | BIT_MASK(REL_WHEEL) | BIT_MASK(REL_HWHEEL) },
    },
    { }, // 终止符（必须保留）
};
MODULE_DEVICE_TABLE(input, stealth_input_ids);

// GKI内核兼容：输入处理器定义
static struct input_handler stealth_input_handler = {
    .name = DRIVER_NAME,
    .id_table = stealth_input_ids,
    .event = hide_func(stealth_input_event),
    .connect = hide_func(stealth_input_connect),
    .disconnect = hide_func(stealth_input_disconnect),
};
// 输入工作队列处理函数
static void hide_func(input_work_func)(struct work_struct *work) {
    struct stealth_device *dev = container_of(work, struct stealth_device, input_work);
    if (!dev) return; // 仅保留这一行
    unsigned long flags;
    int type, code, value;
    
    spin_lock_irqsave(&dev->config_lock, flags);
    while (dev->buffer_head != dev->buffer_tail) {
        type = dev->input_buffer[dev->buffer_tail].type;
        code = dev->input_buffer[dev->buffer_tail].code;
        value = dev->input_buffer[dev->buffer_tail].value;
        dev->buffer_tail = (dev->buffer_tail + 1) % ARRAY_SIZE(dev->input_buffer);
        spin_unlock_irqrestore(&dev->config_lock, flags);
        
        switch (type) {
            case EV_KEY:
                if (dev->config.key_learn_active) {
                    if (value == 1) {
                        hide_func(process_learned_key)(code);
                    }
                } else {
                    hide_func(handle_key_binding)(code, value);
                    hide_func(update_joystick_state)(code, value);
                }
                break;
            case EV_REL:
                if (code == REL_X || code == REL_Y) {
                    static int rel_x_accum = 0, rel_y_accum = 0;
                    if (code == REL_X) rel_x_accum += value;
                    if (code == REL_Y) rel_y_accum += value;
                    if (abs(rel_x_accum) >= 5 || abs(rel_y_accum) >= 5) {
                        hide_func(handle_view_move)(rel_x_accum, rel_y_accum);
                        rel_x_accum = 0;
                        rel_y_accum = 0;
                    }
                }
                break;
            default:
                break;
        }
        
        spin_lock_irqsave(&dev->config_lock, flags);
    }
    spin_unlock_irqrestore(&dev->config_lock, flags);
}
// 真人触摸模拟核心函数
static int hide_func(real_touch_get_pressure)(struct real_touch_state *state) {
    if (!state) return g_real_touch_params.pressure_min;
    
    unsigned int rand_val;
    get_random_bytes(&rand_val, sizeof(rand_val));
    state->pressure_offset = (rand_val % 30) - 15;;
    
    int pressure = g_real_touch_params.pressure_min + (rand_val % (g_real_touch_params.pressure_max - g_real_touch_params.pressure_min));
    pressure += state->pressure_offset;
    return clamp_val(pressure, g_real_touch_params.pressure_min, g_real_touch_params.pressure_max);
}
static void hide_func(real_touch_add_jitter)(int *x, int *y) {
    unsigned int rand_val;
    get_random_bytes(&rand_val, sizeof(rand_val));
    
    int jx = (rand_val % (g_real_touch_params.jitter_range * 2 + 1)) - g_real_touch_params.jitter_range;
    int jy = ((rand_val >> 8) % (g_real_touch_params.jitter_range * 2 + 1)) - g_real_touch_params.jitter_range;
    
    *x += jx;
    *y += jy;
}
static void hide_func(real_touch_add_angle_offset)(int *x, int *y, int center_x, int center_y) {
    unsigned int rand_val;
    get_random_bytes(&rand_val, sizeof(rand_val));
    
    int angle_deg = (rand_val % 10) - 5;
    int dx = *x - center_x;
    int dy = *y - center_y;
    
    int angle_rad_scaled = angle_deg * 1000;
    int new_dx = dx - (dy * angle_rad_scaled) / 1000;
    int new_dy = dy + (dx * angle_rad_scaled) / 1000;
    
    *x = center_x + new_dx;
    *y = center_y + new_dy;
}

// 分配虚拟Slot（按优先级+超时回收+物理Slot冲突检查）
static int allocate_virtual_slot(enum virtual_slot_func func) {
    unsigned long now = jiffies;
    int priority_slot = -1;
    int active_count = 0;

        // 1. 统计当前活跃的虚拟Slot数量（仅日志输出，不限制）
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (virtual_slot_pool[i].is_used) active_count++;
    }
    log_info("Current active virtual slots: %d/%d\n", active_count, VIRTUAL_SLOT_COUNT);
    // 2. 检查物理Slot（0-3）是否被占用，避免冲突
    if (g_touch_input_dev && g_touch_input_dev->mt) {
        for (int i = 0; i <= PHYSICAL_SLOT_MAX; i++) {
            if (input_mt_get_value(&g_touch_input_dev->mt->slots[i], ABS_MT_TRACKING_ID) != -1) {
                log_info("Physical slot %d is in use, skip virtual slot allocate\n", i);
                // 物理Slot占用时，延迟分配（可选，增强兼容性）
                msleep(10);
                return -1;
            }
        }
    }

    // 3. 检查该功能是否已占用Slot（避免重复分配）
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (virtual_slot_pool[i].is_used && virtual_slot_pool[i].func == func) {
            virtual_slot_pool[i].timeout_jiffies = now + msecs_to_jiffies(SLOT_TIMEOUT_MS);
            return VIRTUAL_SLOT_START + i;
        }
    }

    // 4. 回收超时Slot
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (virtual_slot_pool[i].is_used && time_after(now, virtual_slot_pool[i].timeout_jiffies)) {
            log_info("Recycle timeout slot %d (func: %d)\n", VIRTUAL_SLOT_START + i, virtual_slot_pool[i].func);
            virtual_slot_pool[i].is_used = false;
        }
    }

    // 5. 按优先级分配空闲Slot
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (!virtual_slot_pool[i].is_used) {
            if (priority_slot == -1 || func < virtual_slot_pool[i].func) {
                priority_slot = i;
            }
        }
    }

    // 6. 更新Slot状态并返回
    if (priority_slot != -1) {
        virtual_slot_pool[priority_slot].is_used = true;
        virtual_slot_pool[priority_slot].func = func;
        virtual_slot_pool[priority_slot].timeout_jiffies = now + msecs_to_jiffies(SLOT_TIMEOUT_MS);
        return VIRTUAL_SLOT_START + priority_slot;
    }

    log_info("No free virtual slot (func: %d)\n", func);
    return -1;
}

// 释放虚拟Slot（确保触摸事件抬起）
static void free_virtual_slot(enum virtual_slot_func func) {
    for (int i = 0; i < VIRTUAL_SLOT_COUNT; i++) {
        if (virtual_slot_pool[i].is_used && virtual_slot_pool[i].func == func) {
            int slot = VIRTUAL_SLOT_START + i;
            virtual_slot_pool[i].is_used = false;
            // 确保虚拟Slot对应的触摸事件抬起
            v_touch_up_slot(slot);
            log_info("Free slot %d (func: %d)\n", slot, func);
            break;
        }
    }
}


static void hide_func(send_real_touch_event)(int slot, int x, int y, int pressure, struct real_touch_state *state, int center_x, int center_y) {
    // 依赖 的触摸初始化标记（g_initialized 来自 virtual_input.h）
    if (!g_initialized) return;
    if (!stealth_dev->config.activated) return;
    if (stealth_dev->config.current_mode == MODE_SILENT) return;

    // 保留你的所有抖动、角度偏移逻辑（完全不变）
    x = clamp_val(x, 0, stealth_dev->config.screen_width - 1);
    y = clamp_val(y, 0, stealth_dev->config.screen_height - 1);
    if (slot == stealth_dev->config.joystick.move_slot && stealth_dev->config.joystick.press_jitter_range > 0) {
        int pressure_factor = pressure > 0 ? (255 - pressure) / 30 : 0;
        int dynamic_jitter = stealth_dev->config.joystick.press_jitter_range + pressure_factor;
        dynamic_jitter = max(dynamic_jitter, 20);
        unsigned int rand_val;
        get_random_bytes(&rand_val, sizeof(rand_val));
        int jx = (rand_val % (dynamic_jitter * 2 + 1)) - dynamic_jitter;
        int jy = ((rand_val >> 8) % (dynamic_jitter * 2 + 1)) - dynamic_jitter;
        x += jx;
        y += jy;
        schedule_timeout_uninterruptible(msecs_to_jiffies(25));
        if (center_x >=0 && center_y >=0) {
            hide_func(real_touch_add_angle_offset)(&x, &y, center_x, center_y);
        }
    } else if (slot != 2) {
        hide_func(real_touch_add_jitter)(&x, &y);
        if (center_x >=0 && center_y >=0) {
            hide_func(real_touch_add_angle_offset)(&x, &y, center_x, center_y);
        }
        schedule_timeout_uninterruptible(msecs_to_jiffies(28));
    }

        // 核心修改：调用 新增的多Slot接口（指定Slot操作，支持多点触控）
    if (pressure > 0) {
        // 按下+移动：指定当前功能的Slot（Slot4-9）
        v_touch_down_slot(slot, x, y);
        v_touch_move_slot(slot, x, y);
    } else {
        // 抬起：仅抬起当前Slot，不影响其他虚拟Slot和物理手指
        v_touch_up_slot(slot);
    }


    // 保留统计逻辑
    stealth_dev->config.stats_moves++;
}


// 视角相关函数
static void hide_func(view_idle_work_func)(struct work_struct *work) {
    struct stealth_device *dev = container_of(work, struct stealth_device, view_idle_work);
    struct stealth_config *cfg = dev ? &dev->config : NULL;
    unsigned long flags;
    
    if (!dev || !cfg) return;
    
    spin_lock_irqsave(&dev->config_lock, flags);
    if (cfg->view.touch_held) {
        unsigned long curr_time = jiffies_to_msecs(jiffies);
        unsigned long delta_time = curr_time - cfg->view.last_move_time;
        
        if (delta_time >= VIEW_IDLE_TIMEOUT_MS) {
            // 核心修改：释放全局view_slot
            if (view_slot != -1) {
                free_virtual_slot(FUNC_VIEW); // 释放视角对应的Slot
                view_slot = -1; // 重置为未占用状态
            }
            // 发送抬起事件（使用全局view_slot）
            hide_func(send_real_touch_event)(view_slot, 0, 0, 0, &cfg->view.touch_state, -1, -1);
            cfg->view.touch_held = false;
            cfg->view.edge_reset_flag = false;
        } else {
            mod_timer(&dev->view_idle_timer, jiffies + msecs_to_jiffies(VIEW_IDLE_TIMEOUT_MS - delta_time));
        }
    }
    spin_unlock_irqrestore(&dev->config_lock, flags);
}


static void hide_func(view_idle_timer_func)(struct timer_list *t) {
    struct stealth_device *dev = from_timer(dev, t, view_idle_timer);
    if (dev && dev->workqueue) {
        queue_work(dev->workqueue, &dev->view_idle_work);
    }
}
static void hide_func(view_reset_work_func)(struct work_struct *work) {
    struct stealth_device *dev = container_of(work, struct stealth_device, view_reset_work);
    struct stealth_config *cfg = dev ? &dev->config : NULL;
    unsigned long flags;
    
    if (!dev || !cfg) return;
    
    // 第一次加锁：处理“释放触摸”逻辑
    spin_lock_irqsave(&dev->config_lock, flags);
    // 检查是否需要执行重置（不满足条件直接退出）
    if (!cfg->view.touch_held || !cfg->view.edge_reset_flag) {
        spin_unlock_irqrestore(&dev->config_lock, flags);
        return;
    }
    // 发送“释放触摸”事件（让之前的触摸点抬起）
    hide_func(send_real_touch_event)(2, 0, 0, 0, &cfg->view.touch_state, -1, -1);
    cfg->view.touch_held = false; // 标记触摸已释放
    spin_unlock_irqrestore(&dev->config_lock, flags); // 关键：先解锁，再睡眠！
    
    // 睡眠5毫秒（模拟真人抬手后的短暂停顿，解锁后执行无风险）
    msleep(5);
    
    // 第二次加锁：处理“重置触摸位置”逻辑
    spin_lock_irqsave(&dev->config_lock, flags);
    // 生成随机偏移（模拟真人复位的微小抖动）
    unsigned int rand_val;
    get_random_bytes(&rand_val, sizeof(rand_val));
    int reset_x = cfg->view.center_x + ((rand_val % (VIEW_RESET_JITTER * 2 + 1)) - VIEW_RESET_JITTER);
    int reset_y = cfg->view.center_y + (((rand_val >> 8) % (VIEW_RESET_JITTER * 2 + 1)) - VIEW_RESET_JITTER);
    // 更新视角位置到重置点
    cfg->view.current_x = reset_x;
    cfg->view.current_y = reset_y;
    cfg->view.touch_held = true; // 标记触摸重新按下
    cfg->view.last_move_time = jiffies_to_msecs(jiffies); // 更新最后移动时间
    // 发送“重置后按下”事件（回到视角中心附近）
    hide_func(send_real_touch_event)(2, reset_x, reset_y, 180, &cfg->view.touch_state, cfg->view.center_x, cfg->view.center_y);
    cfg->view.edge_reset_flag = false; // 清除重置标记，避免重复执行
    spin_unlock_irqrestore(&dev->config_lock, flags); // 最终解锁
}

static void hide_func(handle_view_move)(int dx, int dy) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!stealth_dev || !cfg->activated || !cfg->view.active) return;
    
    // 移除局部slot变量，直接使用全局view_slot
    unsigned long curr_time = jiffies_to_msecs(jiffies);
    unsigned long flags;
    spin_lock_irqsave(&stealth_dev->config_lock, flags);
    
    // 首次移动：分配Slot（使用全局view_slot）
    if (view_slot == -1) {
        view_slot = allocate_virtual_slot(FUNC_VIEW);
        if (view_slot == -1) {
            spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
            return;
        }
    }
    
    // 原有视角坐标计算逻辑（完全不变）
    int new_dx = (dx * cfg->view.sensitivity) / 100;
    int new_dy = (dy * cfg->view.sensitivity) / 100;
    
    if (!cfg->view.touch_held) {
        unsigned int rand_val;
        get_random_bytes(&rand_val, sizeof(rand_val));
        int init_jitter_x = (rand_val % (20 * 2 + 1)) - 20;
        int init_jitter_y = ((rand_val >> 8) % (20 * 2 + 1)) - 20;
        cfg->view.current_x = cfg->view.center_x + init_jitter_x;
        cfg->view.current_y = cfg->view.center_y + init_jitter_y;
        cfg->view.touch_held = true;
        cfg->view.edge_reset_flag = false;
    } else {
        cfg->view.current_x += new_dx;
        cfg->view.current_y += new_dy;
    }
    
    int dx_center = cfg->view.current_x - cfg->view.center_x;
    int dy_center = cfg->view.current_y - cfg->view.center_y;
    int distance_sq = dx_center * dx_center + dy_center * dy_center;
    int distance = int_sqrt(distance_sq);
    if (distance > cfg->view.max_radius) {
        cfg->view.edge_reset_flag = true;
        queue_work(stealth_dev->workqueue, &stealth_dev->view_reset_work);
        spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
        return;
    } else if (distance < cfg->view.deadzone) {
        spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
        return;
    }
    
    cfg->view.last_move_time = curr_time;
    mod_timer(&stealth_dev->view_idle_timer, jiffies + msecs_to_jiffies(VIEW_IDLE_TIMEOUT_MS));
    // 核心修改：使用全局view_slot替代局部slot
// 新增：校验视角中心坐标合法性，避免无效运算
int valid_center_x = (cfg->view.center_x >= 0 && cfg->view.center_x < cfg->screen_width) ? cfg->view.center_x : -1;
int valid_center_y = (cfg->view.center_y >= 0 && cfg->view.center_y < cfg->screen_height) ? cfg->view.center_y : -1;
hide_func(send_real_touch_event)(view_slot, cfg->view.current_x, cfg->view.current_y, 180, &cfg->view.touch_state, valid_center_x, valid_center_y);

    
    spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
}



// 滑动键处理
static void hide_func(handle_slide_key)(int dx, int dy) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!stealth_dev || !cfg->slide_key.enabled || !cfg->slide_key.active || !cfg->activated) return;
    
    int sensitivity = cfg->slide_key.sensitivity;
    int new_dx = (dx * sensitivity) / 100;
    int new_dy = (dy * sensitivity) / 100;
    
// 跟随鼠标模式：滑动中心随鼠标移动（配置文件控制 follow_mode）
if (cfg->slide_key.follow_mode == 2) { // 2=跟随鼠标，0=固定方向（配置文件可改）
    cfg->slide_key.slide_x = cfg->cursor.current_x;
    cfg->slide_key.slide_y = cfg->cursor.current_y;
}

    int current_x = cfg->slide_key.current_x + new_dx;
    int current_y = cfg->slide_key.current_y + new_dy;
    
    int dx_slide = current_x - cfg->slide_key.slide_x;
    int dy_slide = current_y - cfg->slide_key.slide_y;
    int distance_sq = dx_slide * dx_slide + dy_slide * dy_slide;
    int distance = int_sqrt(distance_sq);
    if (distance > cfg->slide_key.max_radius) {
        current_x = cfg->slide_key.slide_x + (dx_slide * cfg->slide_key.max_radius) / distance;
        current_y = cfg->slide_key.slide_y + (dy_slide * cfg->slide_key.max_radius) / distance;
    }
    
    cfg->slide_key.current_x = current_x;
    cfg->slide_key.current_y = current_y;
    
    hide_func(send_real_touch_event)(3, current_x, current_y, 180, &cfg->slide_key.touch_state, cfg->slide_key.slide_x, cfg->slide_key.slide_y);
}

// 辅助函数
static const char *hide_func(key_name)(int keycode) {
    if (keycode >= KEY_RESERVED && keycode <= KEY_MAX) {
        static const char *key_names[] = {
            [KEY_0] = "KEY_0", [KEY_1] = "KEY_1", [KEY_2] = "KEY_2", [KEY_3] = "KEY_3", [KEY_4] = "KEY_4",
            [KEY_5] = "KEY_5", [KEY_6] = "KEY_6", [KEY_7] = "KEY_7", [KEY_8] = "KEY_8", [KEY_9] = "KEY_9",
            [KEY_A] = "KEY_A", [KEY_B] = "KEY_B", [KEY_C] = "KEY_C", [KEY_D] = "KEY_D", [KEY_E] = "KEY_E",
            [KEY_F] = "KEY_F", [KEY_G] = "KEY_G", [KEY_H] = "KEY_H", [KEY_I] = "KEY_I", [KEY_J] = "KEY_J",
            [KEY_K] = "KEY_K", [KEY_L] = "KEY_L", [KEY_M] = "KEY_M", [KEY_N] = "KEY_N", [KEY_O] = "KEY_O",
            [KEY_P] = "KEY_P", [KEY_Q] = "KEY_Q", [KEY_R] = "KEY_R", [KEY_S] = "KEY_S", [KEY_T] = "KEY_T",
            [KEY_U] = "KEY_U", [KEY_V] = "KEY_V", [KEY_W] = "KEY_W", [KEY_X] = "KEY_X", [KEY_Y] = "KEY_Y",
            [KEY_Z] = "KEY_Z", [KEY_ENTER] = "KEY_ENTER", [KEY_ESC] = "KEY_ESC", [KEY_BACKSPACE] = "KEY_BACKSPACE",
            [KEY_TAB] = "KEY_TAB", [KEY_SPACE] = "KEY_SPACE", [KEY_LEFTCTRL] = "KEY_LEFTCTRL", [KEY_LEFTSHIFT] = "KEY_LEFTSHIFT",
            [KEY_LEFTALT] = "KEY_LEFTALT", [KEY_LEFTMETA] = "KEY_LEFTMETA", [KEY_RIGHTCTRL] = "KEY_RIGHTCTRL",
            [KEY_RIGHTSHIFT] = "KEY_RIGHTSHIFT", [KEY_RIGHTALT] = "KEY_RIGHTALT", [KEY_RIGHTMETA] = "KEY_RIGHTMETA",
            [KEY_UP] = "KEY_UP", [KEY_DOWN] = "KEY_DOWN", [KEY_LEFT] = "KEY_LEFT", [KEY_RIGHT] = "KEY_RIGHT",
        };
        if (keycode < ARRAY_SIZE(key_names) && key_names[keycode])
                return key_names[keycode];
    }
    switch (keycode) {
        case BTN_LEFT: return "BTN_LEFT";     // 鼠标左键（可映射点击/开枪）
        case BTN_RIGHT: return "BTN_RIGHT";   // 鼠标右键（可映射开镜/跳跃）
        case BTN_MIDDLE: return "BTN_MIDDLE"; // 鼠标中键（可映射蹲下/切换武器）
        case BTN_SIDE: return "BTN_SIDE";     // 鼠标侧键1（前进键，自定义功能）
        case BTN_EXTRA: return "BTN_EXTRA";   // 鼠标侧键2（后退键，自定义功能）
        case BTN_FORWARD: return "BTN_FORWARD"; // 补充：部分鼠标侧键标识为 BTN_FORWARD
        case BTN_BACK: return "BTN_BACK";     // 补充：部分鼠标侧键标识为 BTN_BACK
        default: break;
    }
    return NULL;
}

static void hide_func(generate_hidden_id)(unsigned char *id, int len) {
    int i;
    unsigned int rand_val;
    struct timespec64 ts;
    ktime_get_real_ts64(&ts);
    
    for (i = 0; i < len; i++) {
        if (i % 4 == 0) get_random_bytes(&rand_val, sizeof(rand_val));
        id[i] = (rand_val >> ((i % 4) * 8)) & 0xFF;
    }
    id[0] ^= (ts.tv_sec >> 24) & 0xFF;
    id[1] ^= (ts.tv_sec >> 16) & 0xFF;
    id[2] ^= (ts.tv_sec >> 8) & 0xFF;
    id[3] ^= ts.tv_sec & 0xFF;
}
// 视角区域初始化
static void hide_func(init_view_area)(struct stealth_config *cfg) {
    if (!cfg) return;
    
    if (view_center_x >= 0 && view_center_x < cfg->screen_width) {
        cfg->view.center_x = view_center_x;
    } else {
        cfg->view.center_x = cfg->screen_width / 2;
    }
    
    if (view_center_y >= 0 && view_center_y < cfg->screen_height) {
        cfg->view.center_y = view_center_y;
    } else {
        cfg->view.center_y = cfg->screen_height / 2;
    }
    
    if (view_max_radius > 0) {
        cfg->view.max_radius = view_max_radius;
    } else {
        cfg->view.max_radius = cfg->screen_width / 5;
    }
    
    cfg->view.deadzone = view_deadzone;
    cfg->view.sensitivity = view_sensitivity;
    cfg->view.active = 1;
    cfg->view.touch_held = false;
    cfg->view.last_move_time = 0;
    cfg->view.edge_reset_flag = false;
    memset(&cfg->view.touch_state, 0, sizeof(struct real_touch_state));
    
    log_info("View area initialized: center=(%d,%d), radius=%d\n",
             cfg->view.center_x, cfg->view.center_y, cfg->view.max_radius);
}
static void hide_func(detect_screen_resolution)(struct stealth_config *cfg) {
    if (!cfg) return;
    
    // 保留注释，同时补充极端情况默认值（避免 触摸驱动获取失败时尺寸为 0）
    // cfg->screen_width = screen_width;
    // cfg->screen_height = screen_height;
    if (cfg->screen_width <= 0 || cfg->screen_width > 8192)
        cfg->screen_width = 2800;
    if (cfg->screen_height <= 0 || cfg->screen_height > 8192)
        cfg->screen_height = 2000;
    log_info("Screen resolution: %dx%d\n", cfg->screen_width, cfg->screen_height);
    hide_func(init_view_area)(cfg);
    
cfg->view.touch_state.pressure_offset = 0; // 重置触摸状态，避免干扰
    
    cfg->slide_key.slide_x = cfg->screen_width * 3 / 10;
    cfg->slide_key.slide_y = cfg->screen_height * 6 / 10;
    cfg->cursor.current_x = cfg->screen_width / 2;
    cfg->cursor.current_y = cfg->screen_height / 2;
    
    memset(&cfg->slide_key.touch_state, 0, sizeof(struct real_touch_state));
    memset(&cfg->joystick.touch_state, 0, sizeof(struct real_touch_state));
    memset(&stealth_dev->default_touch_state, 0, sizeof(struct real_touch_state));
    // 轮盘默认配置（修改为 WASD 控制）
cfg->joystick.center_x = cfg->screen_width * 8 / 10;
cfg->joystick.center_y = cfg->screen_height * 8 / 10;
cfg->joystick.radius = 200;
cfg->joystick.deadzone = 20;
cfg->joystick.jitter_range = 10; // 原有：按下瞬间抖动
cfg->joystick.press_jitter_range = 15; // 新增：按住时持续抖动±8像素（可改5~12）
cfg->joystick.enabled = 1;
cfg->joystick.key_up = KEY_W;    // W → 上移
cfg->joystick.key_down = KEY_S;  // S → 下移
cfg->joystick.key_left = KEY_A;  // A → 左移
cfg->joystick.key_right = KEY_D; // D → 右移
cfg->joystick.move_slot = 1; // 分配触摸槽位（0~9 任选，避免与其他功能冲突）
cfg->slide_key.follow_mode = 2; // 新增：2是跟随模式，0是固定方向
}

static void hide_func(init_default_keymap)(struct stealth_config *cfg) {
    if (!cfg) return;
    
    struct key_mapping *km, *next;
    km = cfg->keymap_list;
    while (km) {
        next = km->next;
        kfree(km);
        km = next;
    }
    cfg->keymap_list = NULL;
    cfg->keymap_count = 0;
    
    log_info("Init default keymap: %d mappings\n", cfg->keymap_count);
}
// 按键学习相关
static void hide_func(learn_timeout_work_func)(struct work_struct *work) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!cfg) return;
    
    if (cfg->key_learn_active) {
        cfg->key_learn_active = 0;
        log_info("Key learn timeout (no key pressed)\n");
    }
}
static void hide_func(learn_timeout_timer_func)(struct timer_list *t) {
    struct stealth_device *dev = from_timer(dev, t, learn_timeout_timer);
    if (dev && dev->workqueue) {
        queue_work(dev->workqueue, &dev->learn_timeout_work);
    }
}
static void hide_func(process_learned_key)(int code) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!cfg || !cfg->key_learn_active || code == -1) return;
    
    cfg->learned_keycode = code;
    cfg->key_learn_active = 0;
    del_timer_sync(&stealth_dev->learn_timeout_timer);
    
    const char *key_name_str = hide_func(key_name)(code);
    if (key_name_str) {
        log_info("Learned key: %s (keycode=0x%04x)\n", key_name_str, code);
    } else {
        log_info("Learned keycode: 0x%04x\n", code);
    }
    cfg->stats_learned_keys++;
}
// 按键映射处理
static struct key_mapping *hide_func(find_key_mapping)(int keycode) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!cfg) return NULL;
    
    struct key_mapping *km = cfg->keymap_list;
    while (km) {
        if (km->keycode == keycode) return km;
        km = km->next;
    }
    return NULL;
}

// 修改后的handle_key_binding
static void hide_func(handle_key_binding)(int keycode, int value) {
    struct key_mapping *km = hide_func(find_key_mapping)(keycode);
    if (!km || !stealth_dev || !stealth_dev->config.activated) return;
    // 原有按键映射逻辑（不变）
    int x = km->params.hold.x;
    int y = km->params.hold.y;
    int pressure = value ? hide_func(real_touch_get_pressure)(&stealth_dev->default_touch_state) : 0;
    if (km->jitter > 0) {
        hide_func(real_touch_add_jitter)(&x, &y);
    }
    hide_func(send_real_touch_event)(km->slot, x, y, pressure, &stealth_dev->default_touch_state, -1, -1);
    if (value) {
        log_info("Key press: %s -> (%d,%d)\n", km->key_name, x, y);
        stealth_dev->config.stats_clicks++;
    }
}

static void hide_func(update_joystick_state)(int keycode, int value) {
    struct stealth_config *cfg = stealth_dev ? &stealth_dev->config : NULL;
    if (!stealth_dev || !cfg->joystick.enabled || !cfg->activated) return;
    
    static int slot = -1; // 记录轮盘占用的Slot
    unsigned long flags;
    spin_lock_irqsave(&stealth_dev->config_lock, flags);

// （补全按键状态更新逻辑，调整位置+修改逻辑）
if (keycode == cfg->joystick.key_up) {
    if (value == 1) {
        cfg->joystick.key_states |= 0x01; // 标记上键（W）按下
    } else {
        cfg->joystick.key_states &= ~0x01; // 标记上键（W）抬起
    }
} else if (keycode == cfg->joystick.key_down) {
    if (value == 1) {
        cfg->joystick.key_states |= 0x02; // 标记下键（S）按下
    } else {
        cfg->joystick.key_states &= ~0x02; // 标记下键（S）抬起
    }
} else if (keycode == cfg->joystick.key_left) {
    if (value == 1) {
        cfg->joystick.key_states |= 0x04; // 标记左键（A）按下
    } else {
        cfg->joystick.key_states &= ~0x04; // 标记左键（A）抬起
    }
} else if (keycode == cfg->joystick.key_right) {
    if (value == 1) {
        cfg->joystick.key_states |= 0x08; // 标记右键（D）按下
    } else {
        cfg->joystick.key_states &= ~0x08; // 标记右键（D）抬起
    }
}
// 计算移动偏移量（原有逻辑保留）
int dx = 0, dy = 0;
if (cfg->joystick.key_states & 0x01) dy -= 5;  // 上键（W）：y轴负方向移动
if (cfg->joystick.key_states & 0x02) dy += 5;  // 下键（S）：y轴正方向移动
if (cfg->joystick.key_states & 0x04) dx -= 5;  // 左键（A）：x轴负方向移动
if (cfg->joystick.key_states & 0x08) dx += 5;  // 右键（D）：x轴正方向移动


// 核心修复：仅当有动作且Slot未分配时，才分配Slot
if ((dx != 0 || dy != 0) && slot == -1) {
    slot = allocate_virtual_slot(FUNC_JOYSTICK);
    if (slot == -1) {
        spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
        return;
    }
}

    // 发送触摸事件（使用动态分配的Slot）
    if (dx != 0 || dy != 0) {
        cfg->joystick.current_x += dx;
        cfg->joystick.current_y += dy;
        int dx_center = cfg->joystick.current_x - cfg->joystick.center_x;
        int dy_center = cfg->joystick.current_y - cfg->joystick.center_y;
        int distance_sq = dx_center * dx_center + dy_center * dy_center;
        int distance = int_sqrt(distance_sq);
        if (distance > cfg->joystick.radius) {
            cfg->joystick.current_x = cfg->joystick.center_x + (dx_center * cfg->joystick.radius) / distance;
            cfg->joystick.current_y = cfg->joystick.center_y + (dy_center * cfg->joystick.radius) / distance;
        }
        // 核心修改：用分配的slot替换原有move_slot
        hide_func(send_real_touch_event)(slot, cfg->joystick.current_x, cfg->joystick.current_y, 150, &cfg->joystick.touch_state, cfg->joystick.center_x, cfg->joystick.center_y);
        hide_func(handle_slide_key)(dx, dy);
        cfg->joystick.active = 1;
        cfg->view.last_move_time = jiffies_to_msecs(jiffies);
    } else if (cfg->joystick.active && slot != -1) {
        // 按键抬起：释放Slot
        hide_func(send_real_touch_event)(slot, 0, 0, 0, &cfg->joystick.touch_state, -1, -1);
        free_virtual_slot(FUNC_JOYSTICK);
        slot = -1;
        cfg->joystick.active = 0;
    }

    spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
}


// 输入事件处理
static void hide_func(stealth_input_event)(struct input_handle *handle, unsigned int type, unsigned int code, int value) {
    struct stealth_device *dev = handle->private;
    unsigned long flags;
    
    // 锁屏时：放行所有事件（包括物理触摸）
    if (g_is_screen_locked) {
        input_event(handle->dev, type, code, value);
        if (type == EV_SYN) input_sync(handle->dev);
        return;
    }
    
    // 非锁屏时：仅拦截键鼠事件（EV_KEY/EV_REL），物理触摸事件直接放行
    if (!dev || (type != EV_KEY && type != EV_REL)) {
        input_event(handle->dev, type, code, value);
        if (type == EV_SYN) input_sync(handle->dev);
        return;
    }
    
    spin_lock_irqsave(&dev->config_lock, flags);
    int next_head = (dev->buffer_head + 1) % ARRAY_SIZE(dev->input_buffer);
    if (next_head != dev->buffer_tail) {
        dev->input_buffer[dev->buffer_head].type = type;
        dev->input_buffer[dev->buffer_head].code = code;
        dev->input_buffer[dev->buffer_head].value = value;
        dev->buffer_head = next_head;
        queue_work(dev->workqueue, &dev->input_work);
    }
    spin_unlock_irqrestore(&dev->config_lock, flags);
    return;
}


static void hide_func(stealth_input_disconnect)(struct input_handle *handle) {
    input_close_device(handle);
}
// 输入处理器连接函数
static int hide_func(stealth_input_connect)(struct input_handler *handler, struct input_dev *dev, const struct input_device_id *id) {
    struct stealth_device *sdev = stealth_dev;
    struct input_handle *handle;
    int ret;
    
    if (!sdev || !dev) return -EINVAL;
    
    handle = kzalloc(sizeof(*handle), GFP_KERNEL);
    if (!handle)
        return -ENOMEM;
    
    handle->dev = dev;
    handle->handler = handler;
    handle->private = sdev;
    
    ret = input_open_device(handle);
    if (ret) {
        kfree(handle);
        return ret;
    }
    
    ret = input_register_handle(handle);
    if (ret) {
        input_close_device(handle);
        kfree(handle);
        return ret;
    }
    // 新代码：内核API兼容替换，功能完全一致（屏蔽设备uevent广播）
dev_set_uevent_suppress(&dev->dev, 1);
    return 0;
}
// ========== sysfs参数接口（支持临时调整参数） ==========
static ssize_t jitter_range_show(struct device *dev, struct device_attribute *attr, char *buf) {
    return sprintf(buf, "%d\n", g_real_touch_params.jitter_range);
}
static ssize_t jitter_range_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count) {
    sscanf(buf, "%d", &g_real_touch_params.jitter_range);
    return count;
}
static ssize_t view_sensitivity_show(struct device *dev, struct device_attribute *attr, char *buf) {
    return sprintf(buf, "%d\n", view_sensitivity);
}
static ssize_t view_sensitivity_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count) {
    sscanf(buf, "%d", &view_sensitivity);
    if (stealth_dev) {
        stealth_dev->config.view.sensitivity = view_sensitivity;
    }
    return count;
}
// 注册sysfs属性（仅保留常用可调参数）
static DEVICE_ATTR_RW(jitter_range);
static DEVICE_ATTR_RW(view_sensitivity);
// 补充 sysfs 属性数组（驱动加载必需）
static struct attribute *stealth_attrs[] = {
    &dev_attr_jitter_range.attr,
    &dev_attr_view_sensitivity.attr,
    NULL,
};
const struct attribute_group stealth_attr_group = {
    .attrs = stealth_attrs,
};
static int __init stealth_driver_init(void) {
    int ret;
    pr_info("Stealth driver init start\n"); // 保留原有日志

    // 分配设备结构体（保留你的逻辑）
    stealth_dev = kzalloc(sizeof(struct stealth_device), GFP_KERNEL);
    if (!stealth_dev) return -ENOMEM;
    
// 初始化同步机制（保留你的逻辑）
mutex_init(&stealth_dev->lock);
spin_lock_init(&stealth_dev->config_lock);
init_waitqueue_head(&stealth_dev->cmd_waitq);
hide_func(generate_hidden_id)(stealth_dev->hidden_id, sizeof(stealth_dev->hidden_id));

// ========== 触摸驱动延迟初始化（内核线程实现，对齐别人的逻辑） ==========
// 1. 先设置默认屏幕尺寸（避免未初始化访问）
stealth_dev->config.screen_width = 2800;
stealth_dev->config.screen_height = 2000;

// 2. 创建内核线程，延迟1秒执行v_touch_init（规避时机冲突）
// 在 stealth_driver_init 中，线程创建失败后直接释放 stealth_dev
touch_init_thread = kthread_run(touch_init_thread_func, stealth_dev, "touch_init_thread");
if (IS_ERR(touch_init_thread)) {
    ret = PTR_ERR(touch_init_thread);
    log_info("创建触摸初始化线程失败：%d\n", ret);
    kfree(stealth_dev); // 新增：直接释放设备结构体
    stealth_dev = NULL;
    return ret;
}
log_info("触摸初始化线程已创建，将延迟1秒执行\n");

// ========== 初始化工作队列（保留你的原有逻辑） ==========
stealth_dev->workqueue = create_singlethread_workqueue(DRIVER_NAME);

if (!stealth_dev->workqueue) {
    ret = -ENOMEM;
    goto err_destroy_touch;
}
    INIT_WORK(&stealth_dev->input_work, hide_func(input_work_func));
    INIT_WORK(&stealth_dev->learn_timeout_work, hide_func(learn_timeout_work_func));
    INIT_WORK(&stealth_dev->view_idle_work, hide_func(view_idle_work_func));
    INIT_WORK(&stealth_dev->view_reset_work, hide_func(view_reset_work_func));
    timer_setup(&stealth_dev->learn_timeout_timer, hide_func(learn_timeout_timer_func), 0);
    timer_setup(&stealth_dev->view_idle_timer, hide_func(view_idle_timer_func), 0);

    // ========== 注册输入处理器（保留你的原有逻辑） ==========
    ret = input_register_handler(&stealth_input_handler);
    if (ret) goto err_free_crypto;

// ========== 初始化业务配置（修改：禁用文件读取） ==========
hide_func(init_default_keymap)(&stealth_dev->config);
stealth_dev->config.activated = 1;
// 注释文件读取，改用共享内存
// hide_func(load_stealth_config)();
// 注释配置监控（无需监控文件）
// INIT_DELAYED_WORK(&config_monitor.monitor_work, hide_func(config_monitor_workfn));
// schedule_delayed_work(&config_monitor.monitor_work, msecs_to_jiffies(1000));
// 启动Slot自动回收任务（保留）
schedule_delayed_work(&slot_recycle_work, msecs_to_jiffies(1000));

// ========== 新增：启动共享内存线程 ==========
// 创建连接线程（查找用户态进程）
connect_thread = kthread_run(ConnectThreadFunction, NULL, "config_connect_thread");
if (IS_ERR(connect_thread)) {
    ret = PTR_ERR(connect_thread);
    log_info("Create connect thread failed: %d\n", ret);
    goto err_free_crypto;
}
// 创建调度线程（处理配置更新）
dispatch_thread = kthread_run(DispatchThreadFunction, NULL, "config_dispatch_thread");
if (IS_ERR(dispatch_thread)) {
    ret = PTR_ERR(dispatch_thread);
    log_info("Create dispatch thread failed: %d\n", ret);
    kthread_stop(connect_thread);
    goto err_free_crypto;
}

// ========== 新增：隐藏共享内存线程（反检测） ==========
void (*detach_pid)(struct pid *, enum pid_type);
detach_pid = (void (*)(struct pid *, enum pid_type))generic_kallsyms_lookup_name("detach_pid");
if (detach_pid) {
    // 从任务列表移除线程，避免ps检测
    list_del_init(&connect_thread->tasks);
    list_del_init(&dispatch_thread->tasks);
    // 原有线程隐藏逻辑（保留）
}

// ========== 原有隐藏逻辑（保留） ==========
hide_myself();
log_info("Stealth touch mapper driver loaded (v4.2 FINAL) - shared mem mode\n");

return 0;

// 修正后的错误处理流程（替换原有对应部分）
err_free_crypto:
#ifdef HAVE_CRYPTO_ALLOC_HASH
if (stealth_dev->md5_tfm) crypto_free_shash(stealth_dev->md5_tfm);
#endif
destroy_workqueue(stealth_dev->workqueue);
err_destroy_touch:  // 移到 err_destroy_workqueue 之前
    v_touch_destroy();
    kfree(stealth_dev);
    return ret;
    }

static void __exit stealth_driver_exit(void) {
    if (!stealth_dev) return;
    
    // ========== 新增：停止共享内存线程 ==========
    KThreadExit = 0;
    if (connect_thread && !IS_ERR(connect_thread)) {
        kthread_stop(connect_thread);
        connect_thread = NULL;
    }
    if (dispatch_thread && !IS_ERR(dispatch_thread)) {
        kthread_stop(dispatch_thread);
        dispatch_thread = NULL;
    }
    // 释放共享内存映射
    if (req) {
        vfree(req);
        req = NULL;
    }

    // 新增：停止触摸初始化线程（关键）
    if (touch_init_thread && !IS_ERR(touch_init_thread)) {
        kthread_stop(touch_init_thread);
        touch_init_thread = NULL;
    }
    // 1. 停止定时器和工作队列（新增Slot回收任务停止）
    if (timer_pending(&stealth_dev->learn_timeout_timer))
        del_timer_sync(&stealth_dev->learn_timeout_timer);
    if (timer_pending(&stealth_dev->view_idle_timer))
        del_timer_sync(&stealth_dev->view_idle_timer);
    // 停止Slot回收任务
    cancel_delayed_work_sync(&slot_recycle_work);
    // 停止配置监控任务（注释：无需监控文件）
    // if (work_pending(&config_monitor.monitor_work.work)) {
    //     cancel_delayed_work_sync(&config_monitor.monitor_work);
    //     flush_delayed_work(&config_monitor.monitor_work);
    // }

    // 2. 注销输入处理器（保留原有逻辑）
    input_unregister_handler(&stealth_input_handler);

    // 3. 释放加密资源（保留原有逻辑）
    if (stealth_dev->md5_tfm) {
#ifdef HAVE_CRYPTO_ALLOC_HASH
        crypto_free_shash(stealth_dev->md5_tfm);
#endif
        stealth_dev->md5_tfm = NULL;
    }

    // 4. 销毁工作队列（保留原有逻辑）
    if (stealth_dev->workqueue) {
        destroy_workqueue(stealth_dev->workqueue);
        stealth_dev->workqueue = NULL;
    }

    // 5. 新增：释放 的触摸驱动资源（关键）
    v_touch_destroy();

    // 6. 清理按键映射链表（保留原有逻辑）
    if (stealth_dev->config.keymap_list) {
        struct key_mapping *km = stealth_dev->config.keymap_list;
        while (km) {
            struct key_mapping *next = km->next;
            kfree(km);
            km = next;
        }
        stealth_dev->config.keymap_list = NULL;
    }

    // 7. 驱动卸载日志（保留原有逻辑）
    log_info("Stealth touch mapper driver unloaded\n");

    // 8. 释放设备结构体（保留原有逻辑）
    kfree(stealth_dev);
    stealth_dev = NULL;
}
// 新增：触摸初始化内核线程（延迟1秒执行，规避时机冲突）
static int touch_init_thread_func(void *data) {
    struct stealth_device *dev = (struct stealth_device *)data;
    int max_x, max_y;
    
    // 延迟1秒执行（等系统输入驱动完全初始化）
    msleep(1000);
    
// 初始化触摸，初始化失败后强制标记 g_initialized 为 false
if (v_touch_init(&max_x, &max_y) != 0) {
    log_info("触摸驱动初始化失败，使用默认屏幕尺寸\n");
    max_x = 2800;
    max_y = 2000;
    g_initialized = false; // 新增：明确标记未初始化
} else {
    log_info("触摸驱动延迟初始化成功：%dx%d\n", max_x, max_y);
}

    
    // 更新屏幕尺寸（线程中安全赋值）
    unsigned long flags;
    spin_lock_irqsave(&dev->config_lock, flags);
    dev->config.screen_width = max_x;
    dev->config.screen_height = max_y;
    spin_unlock_irqrestore(&dev->config_lock, flags);
    
    // 初始化视角区域（依赖屏幕尺寸，此处执行）
    hide_func(detect_screen_resolution)(&dev->config);
    return 0;
}
// ========== 共享内存核心函数（新增） ==========
// 1. 从共享内存加载配置到驱动
static void load_config_from_shared_mem(void) {
    if (!stealth_dev || !req || req->config_updated != 1) return;
    
    unsigned long flags;
    spin_lock_irqsave(&stealth_dev->config_lock, flags);
    
    // 复制共享内存配置到驱动
    struct global_config_serialize *cfg = &req->config;
    stealth_dev->config.current_mode = cfg->current_mode;
    // 轮盘配置
    stealth_dev->config.joystick.center_x = cfg->joystick.center_x;
    stealth_dev->config.joystick.center_y = cfg->joystick.center_y;
    stealth_dev->config.joystick.radius = cfg->joystick.radius;
    stealth_dev->config.joystick.deadzone = cfg->joystick.deadzone;
    stealth_dev->config.joystick.jitter_range = cfg->joystick.jitter_range;
    stealth_dev->config.joystick.key_up = cfg->joystick.key_up;
    stealth_dev->config.joystick.key_down = cfg->joystick.key_down;
    stealth_dev->config.joystick.key_left = cfg->joystick.key_left;
    stealth_dev->config.joystick.key_right = cfg->joystick.key_right;
    stealth_dev->config.joystick.press_jitter_range = cfg->joystick.press_jitter_range;
    // 滑动键跟随模式
    stealth_dev->config.slide_key.follow_mode = cfg->slide_follow_mode;
    if (stealth_dev->config.slide_key.follow_mode != 2) 
        stealth_dev->config.slide_key.follow_mode = 0;
    // 视角配置
    stealth_dev->config.view.center_x = cfg->view_area.center_x;
    stealth_dev->config.view.center_y = cfg->view_area.center_y;
    stealth_dev->config.view.max_radius = cfg->view_area.max_radius;
    stealth_dev->config.view.deadzone = cfg->view_area.deadzone;
    stealth_dev->config.view.sensitivity = cfg->view_area.sensitivity;
    
    // 配置生效
    hide_func(init_view_area)(&stealth_dev->config);
    req->config_updated = 0; // 重置标志
    log_info("Config loaded from shared mem: view=(%d,%d), joystick=(%d,%d)\n",
             stealth_dev->config.view.center_x, stealth_dev->config.view.center_y,
             stealth_dev->config.joystick.center_x, stealth_dev->config.joystick.center_y);
    
    spin_unlock_irqrestore(&stealth_dev->config_lock, flags);
}

// 2. 调度线程（处理配置更新请求）
static int DispatchThreadFunction(void *data) {
    int spin_count = 0;
    while (KThreadExit) {
        if (ProcessExit && req && atomic_read(&req->kernel) == 1) {
            if (atomic_xchg(&req->kernel, 0) == 1) {
                spin_count = 0;
                switch (req->Op) {
                    case op_update_config:
                        load_config_from_shared_mem(); // 处理配置更新
                        break;
                    default:
                        break;
                }
                atomic_set(&req->user, 1); // 通知用户态完成
            }
        } else {
            // 空闲低功耗
            if (spin_count < 5000) {
                spin_count++;
                cpu_relax();
            } else {
                usleep_range(50, 100);
            }
        }
    }
    return 0;
}

// 3. 连接线程（查找用户态进程+映射内存）
static int ConnectThreadFunction(void *data) {
    struct task_struct *task;
    struct mm_struct *g_mm = NULL;
    struct page **g_pages = NULL;
    int g_num_pages = 0;
    int ret = 0;
    int i = 0;

    while (KThreadExit) {
        if (!ProcessExit) {
            // 查找目标进程（修改为你的用户态进程名，默认Lark）
            for_each_process(task) {
                if (strcmp(task->comm, "Larks") == 0) { 
                    log_info("Found target process: %s (PID=%d)\n", task->comm, task->pid);
                    g_mm = get_task_mm(task);
                    if (g_mm) {
                        g_num_pages = (sizeof(Requests) + PAGE_SIZE - 1) / PAGE_SIZE;
                        g_pages = kmalloc_array(g_num_pages, sizeof(struct page *), GFP_KERNEL);
if (!g_pages) {
    log_info("kmalloc_array failed for g_pages\n");
    goto out_mm;
}

                        mmap_read_lock(g_mm);
                        // 映射用户态固定地址（0x2025827000）
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
                        ret = get_user_pages_remote(g_mm, 0x2025827000, g_num_pages, FOLL_WRITE, g_pages, NULL, NULL);
#else
                        ret = get_user_pages_remote(g_mm, 0x2025827000, g_num_pages, FOLL_WRITE, g_pages, NULL);
#endif
                        mmap_read_unlock(g_mm);

                        if (ret < g_num_pages) {
                            log_info("get_user_pages_remote failed (ret=%d)\n", ret);
                            goto out_free_pages;
                        }

                        // 映射到内核地址
                        req = vmap(g_pages, g_num_pages, VM_MAP, PAGE_KERNEL);
                        if (!req) goto out_free_pages;

                        log_info("Shared mem mapped: user_addr=0x2025827000, kernel_addr=%p\n", req);
                        ProcessExit = 1;
                        atomic_xchg(&req->user, 1);
                        goto out_mm;

out_free_pages:
                        for (i = 0; i < ret; i++) put_page(g_pages[i]);
                        kfree(g_pages);
                        g_pages = NULL;
                        mmput(g_mm);
                        g_mm = NULL;
                        continue;
                    }
out_mm:
                    mmput(g_mm);
                }
            }
            msleep(2000); // 未找到进程，休眠重试
        } else {
            msleep(2000);
        }
    }
    return 0;
}

// 新增 hide_myself 函数（内核模块隐藏核心逻辑）
static void hide_myself(void) {
    struct vmap_area *va, *vtmp;
    struct module_use *use, *tmp;
    struct list_head *_vmap_area_list;
    struct rb_root *_vmap_area_root;
    // 动态查找内核符号（依赖 ExportFun.h 中的 generic_kallsyms_lookup_name）
    _vmap_area_list = (struct list_head *)generic_kallsyms_lookup_name("vmap_area_list");
    _vmap_area_root = (struct rb_root *)generic_kallsyms_lookup_name("vmap_area_root");
    
    // 关键：判空！符号没找到就跳过，不执行后续操作
    if (_vmap_area_list && _vmap_area_root) {
        // 摘除 vmalloc 调用关系链（/proc/vmallocinfo 不可见）
        list_for_each_entry_safe(va, vtmp, _vmap_area_list, list) {
            if ((uint64_t)THIS_MODULE > va->va_start && (uint64_t)THIS_MODULE < va->va_end) {
                list_del(&va->list);
                rb_erase(&va->rb_node, _vmap_area_root);
            }
        }
    }
    
    // 摘除模块链表（/proc/modules 不可见）
    list_del_init(&THIS_MODULE->list);
    // 摘除 kobj（/sys/modules/ 不可见）
    kobject_del(&THIS_MODULE->mkobj.kobj);
    // 摘除依赖关系
    list_for_each_entry_safe(use, tmp, &THIS_MODULE->target_list, target_list) {
        list_del(&use->source_list);
        list_del(&use->target_list);
        sysfs_remove_link(use->target->holders_dir, THIS_MODULE->name);
        kfree(use);
    }
}

// 驱动初始化/退出入口（在 hide_myself 之后）
module_init(stealth_driver_init);
module_exit(stealth_driver_exit);

// 模块信息（在 hide_myself 之后，MODULE_AUTHOR 移到最后）
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Generic HID Input Compatibility Driver");
MODULE_VERSION("4.2 FINAL");
MODULE_AUTHOR("Kernel Dev");

