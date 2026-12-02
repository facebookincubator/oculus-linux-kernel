/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Copyright (c) 2015-2021, The Linux Foundation. All rights reserved.
 */

#ifndef _DSI_DISPLAY_H_
#define _DSI_DISPLAY_H_

#include <linux/types.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/of_device.h>
#include <linux/firmware.h>
#include <linux/ktime.h>
#include <drm/drm_crtc.h>
#include <drm/drm_bridge.h>

#include "msm_drv.h"
#include "sde_cesta.h"
#include "dsi_defs.h"
#include "dsi_ctrl.h"
#include "dsi_phy.h"
#include "dsi_panel.h"
#include "hfi_adapter.h"

#define MAX_DSI_CTRLS_PER_DISPLAY             2
#define DSI_CLIENT_NAME_SIZE		20
#define MAX_CMDLINE_PARAM_LEN	 512
#define MAX_CMD_PAYLOAD_SIZE	256
#define MAX_MISR_MODULES        4

#define DSI_MODE_MATCH_ACTIVE_TIMINGS (1 << 0)
#define DSI_MODE_MATCH_PORCH_TIMINGS (1 << 1)
#define DSI_MODE_MATCH_FULL_TIMINGS (DSI_MODE_MATCH_ACTIVE_TIMINGS | DSI_MODE_MATCH_PORCH_TIMINGS)
#define DSI_MODE_MATCH_DSC_CONFIG (1 << 2)
#define DSI_MODE_MATCH_NONDSC_BPP_CONFIG (1 << 3)
#define DSI_MODE_MATCH_EMSYNC_FPS (1 << 4)
#define DSI_TX_CMD_BUF_SIZE (SZ_4K * 4)

/*
 * DSI Validate Mode modifiers
 * @DSI_VALIDATE_FLAG_ALLOW_ADJUST:	Allow mode validation to also do fixup
 */
#define DSI_VALIDATE_FLAG_ALLOW_ADJUST	0x1

/**
 * enum dsi_display_selection_type - enumerates DSI display selection types
 * @DSI_PRIMARY:    primary DSI display selected from module parameter
 * @DSI_SECONDARY:  Secondary DSI display selected from module parameter
 * @MAX_DSI_ACTIVE_DISPLAY: Maximum acive displays that can be selected
 */
enum dsi_display_selection_type {
	DSI_PRIMARY = 0,
	DSI_SECONDARY,
	MAX_DSI_ACTIVE_DISPLAY,
};

/**
 * enum dsi_display_type - enumerates DSI display types
 * @DSI_DISPLAY_SINGLE:       A panel connected on a single DSI interface.
 * @DSI_DISPLAY_EXT_BRIDGE:   A bridge is connected between panel and DSI host.
 *			      It utilizes a single DSI interface.
 * @DSI_DISPLAY_SPLIT:        A panel that utilizes more than one DSI
 *			      interfaces.
 * @DSI_DISPLAY_SPLIT_EXT_BRIDGE: A bridge is present between panel and DSI
 *				  host. It utilizes more than one DSI interface.
 */
enum dsi_display_type {
	DSI_DISPLAY_SINGLE = 0,
	DSI_DISPLAY_EXT_BRIDGE,
	DSI_DISPLAY_SPLIT,
	DSI_DISPLAY_SPLIT_EXT_BRIDGE,
	DSI_DISPLAY_MAX,
};

/**
 * struct dsi_display_ctrl - dsi ctrl/phy information for the display
 * @ctrl:           Handle to the DSI controller device.
 * @ctrl_of_node:   pHandle to the DSI controller device.
 * @dsi_ctrl_idx:   DSI controller instance id.
 * @power_state:    Current power state of the DSI controller.
 * @phy:                  Handle to the DSI PHY device.
 * @phy_of_node:          pHandle to the DSI PHY device.
 * @phy_enabled:          PHY power status.
 */
struct dsi_display_ctrl {
	/* controller info */
	struct dsi_ctrl *ctrl;
	struct device_node *ctrl_of_node;
	u32 dsi_ctrl_idx;

	enum dsi_power_state power_state;

	/* phy info */
	struct msm_dsi_phy *phy;
	struct device_node *phy_of_node;

	bool phy_enabled;
};
/**
 * struct dsi_display_boot_param - defines DSI boot display selection
 * @name:Name of DSI display selected as a boot param.
 * @boot_disp_en:bool to indicate dtsi availability of display node
 * @is_primary:bool to indicate whether current display is primary display
 * @length:length of DSI display.
 * @cmdline_topology: Display topology shared from kernel command line.
 */
struct dsi_display_boot_param {
	char name[MAX_CMDLINE_PARAM_LEN];
	char *boot_param;
	bool boot_disp_en;
	int length;
	struct device_node *node;
	int cmdline_topology;
	void *disp;
};

/**
 * struct dsi_display_clk_info - dsi display clock source information
 * @pll_clks:  PLL clocks for DSI.
 */
struct dsi_display_clk_info {
	struct dsi_clk_link_set pll_clks;
};

/**
 * struct dsi_display_ext_bridge - dsi display external bridge information
 * @display:           Pointer of DSI display.
 * @node_of:           Bridge node created from bridge driver.
 * @bridge:            Bridge created from bridge driver
 * @orig_funcs:        Bridge function from bridge driver (split mode only)
 * @bridge_funcs:      Overridden function from bridge driver (split mode only)
 */
struct dsi_display_ext_bridge {
	void *display;
	struct device_node *node_of;
	struct drm_bridge *bridge;
	const struct drm_bridge_funcs *orig_funcs;
	struct drm_bridge_funcs bridge_funcs;
};

struct dsi_display;

/**
 * struct dsi_misr_values - Cached MISR values
 * @count: number of modules
 * @misr_values: MISR values obtained
 */
struct dsi_misr_values {
	u32 count;
	u32 misr_values[MAX_MISR_MODULES];
};

/**
 * struct dsi_display_ops - dsi display ops for dcp/hwio
 * @set_mode:                   Set a given mode
 * @display_prepare:                Prepare Display
 * @display_enable:             Enable Display
 * @post_enable:                Post Enable Display
 * @pre_disable:                Pre Disable Display
 * @display_disable:                Disable Display
 * @display_unprepare:              Unprepare Display
 * @misr_setup:                 Configure MISR Params
 * @misr_read:                  Read MISR data
 * @get_modes:                  Get supported modes from panel devicetree
 * @register_dpu_conn_ops:          Register DPU connector Ops
 */
struct dsi_display_ops {
	int(*set_mode[MSM_DISP_OP_MAX]) (struct dsi_display *display,
			struct dsi_display_mode *mode);
	int(*display_prepare[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*display_enable[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*post_enable[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*pre_disable[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*display_disable[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*display_unprepare[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*misr_setup[MSM_DISP_OP_MAX]) (struct dsi_display *display);
	int(*misr_read[MSM_DISP_OP_MAX]) (struct dsi_display *display);
};

/**
 * struct dsi_display - dsi display information
 * @pdev:             Pointer to platform device.
 * @drm_dev:          DRM device associated with the display.
 * @drm_conn:         Pointer to DRM connector associated with the display
 * @ext_conn:         Pointer to external connector attached to DSI connector
 * @name:             Name of the display.
 * @display_type:     Display type as defined in device tree.
 * @list:             List pointer.
 * @is_active:        Is display active.
 * @is_cont_splash_enabled:  Is continuous splash enabled
 * @sw_te_using_wd:   Is software te enabled
 * @display_lock:     Mutex for dsi_display interface.
 * @disp_te_gpio:     GPIO for panel TE interrupt.
 * @is_te_irq_enabled:bool to specify whether TE interrupt is enabled.
 * @esd_te_gate:      completion gate to signal TE interrupt.
 * @ctrl_count:       Number of DSI interfaces required by panel.
 * @ctrl:             Controller information for DSI display.
 * @panel:            Handle to DSI panel.
 * @panel_node:       pHandle to DSI panel actually in use.
 * @ext_bridge:       External bridge information for DSI display.
 * @ext_bridge_cnt:   Number of external bridges
 * @modes:            Array of probed DSI modes
 * @type:             DSI display type.
 * @clk_master_idx:   The master controller for controlling clocks. This is an
 *		      index into the ctrl[MAX_DSI_CTRLS_PER_DISPLAY] array.
 * @cmd_master_idx:   The master controller for sending DSI commands to panel.
 * @video_master_idx: The master controller for enabling video engine.
 * @is_master:        Indicates whether this display is master in sync mode.
 * @dyn_bit_clk:      The DSI bit clock rate dynamically set by user mode client.
 * @dyn_bit_clk_pending: Flag indicating the pending DSI dynamic bit clock rate change.
 * @cached_clk_rate:  The cached DSI clock rate set dynamically by sysfs.
 * @clkrate_change_pending: Flag indicating the pending DSI clock re-enabling.
 * @clock_info:       Clock sourcing for DSI display.
 * @config:           DSI host configuration information.
 * @lane_map:         Lane mapping between DSI host and Panel.
 * @cmdline_topology: Display topology shared from kernel command line.
 * @cmdline_timing:   Display timing shared from kernel command line.
 * @is_tpg_enabled:   TPG state.
 * @poms_pending;      Flag indicating the pending panel operating mode switch.
 * @ulps_enabled:     ulps state.
 * @clamp_enabled:    clamp state.
 * @phy_idle_power_off:   PHY power state.
 * @twm_enabled:      Boolean to indicate twm enabled.
 * @host:             DRM MIPI DSI Host.
 * @bridge:           Pointer to DRM bridge object.
 * @cmd_engine_refcount:  Reference count enforcing single instance of cmd eng
 * @clk_mngr:         DSI clock manager.
 * @dsi_clk_handle:   DSI clock handle.
 * @mdp_clk_handle:   MDP clock handle.
 * @root:             Debugfs root directory
 * @misr_enable       Frame MISR enable/disable
 * @misr_frame_count  Number of frames to accumulate the MISR value
 * @misr_vals         MISR values
 * @esd_trigger       field indicating ESD trigger through debugfs
 * @poms_te_work      POMS delayed work for disabling panel TE
 * @te_source         vsync source pin information
 * @clk_gating_config Clocks for which clock gating needs to be enabled
 * @queue_cmd_waits   Indicates if wait for dma commands done has to be queued.
 * @post_cmd_tx_workq: Pointer to the workqueue of post command transfer work.
 * @is_active:        status of the display
 * @trusted_vm_env:   Set to true, it the executing VM is Trusted VM.
 *                    Set to false, otherwise.
 * @hw_ownership:     Indicates if VM owns the hardware resources.
 * @tx_cmd_buf_ndx:   Index to the DSI debugfs TX CMD buffer.
 * @cmd_set:	      Debugfs TX cmd set.
 * @dsi_hfi_info:         HFI adapter information
 * @display_ops:          HWIO/HFI display ops
 * @enabled:	      Boolean to indicate display enabled.
 * @paddr:            Physical address of DSI TX CMD buffer
 */
struct dsi_display {
	struct platform_device *pdev;
	struct drm_device *drm_dev;
	struct drm_connector *drm_conn;
	struct drm_connector *ext_conn;

	const char *name;
	const char *display_type;
	struct list_head list;
	bool is_cont_splash_enabled;
	bool sw_te_using_wd;
	struct mutex display_lock;
	int disp_te_gpio;
	bool is_te_irq_enabled;
	struct completion esd_te_gate;

	u32 ctrl_count;
	struct dsi_display_ctrl ctrl[MAX_DSI_CTRLS_PER_DISPLAY];

	/* panel info */
	struct dsi_panel *panel;
	struct device_node *panel_node;
	struct device_node *parser_node;
	s64 enable_send_ns;
	s64 enable_reply_ns;
	s64 post_enable_send_ns;
	s64 post_enable_reply_ns;

	/* external bridge */
	struct dsi_display_ext_bridge ext_bridge[MAX_DSI_CTRLS_PER_DISPLAY];
	u32 ext_bridge_cnt;

	struct dsi_display_mode *modes;

	enum dsi_display_type type;
	u32 clk_master_idx;
	u32 cmd_master_idx;
	u32 video_master_idx;

	bool is_master;

	/* dynamic DSI clock info*/
	u32 dyn_bit_clk;
	bool dyn_bit_clk_pending;
	u32 cached_clk_rate;
	atomic_t clkrate_change_pending;

	struct dsi_display_clk_info clock_info;
	struct dsi_host_config config;
	struct dsi_lane_map lane_map;
	int cmdline_topology;
	int cmdline_timing;
	bool is_tpg_enabled;
	bool poms_pending;
	bool ulps_enabled;
	bool clamp_enabled;
	bool phy_idle_power_off;
	bool twm_enabled;
	struct drm_gem_object *tx_cmd_buf;
	u32 cmd_buffer_size;
	u64 cmd_buffer_iova;
	void *vaddr;
	struct msm_gem_address_space *aspace;
	phys_addr_t paddr;

	struct mipi_dsi_host host;
	struct dsi_bridge    *bridge;
	u32 cmd_engine_refcount;

	void *clk_mngr;
	void *dsi_clk_handle;
	void *mdp_clk_handle;

	/* DEBUG FS */
	struct dentry *root;

	bool misr_enable;
	u32 misr_frame_count;
	struct dsi_misr_values misr_vals;
	u32 esd_trigger;
	/* multiple dsi error handlers */
	struct workqueue_struct *err_workq;
	struct work_struct fifo_underflow_work;
	struct work_struct fifo_overflow_work;
	struct work_struct lp_rx_timeout_work;

	/* panel te delayed work */
	struct delayed_work poms_te_work;

	/* firmware panel data */
	const struct firmware *fw;
	void *parser;

	struct dsi_display_boot_param *boot_disp;

	u32 te_source;
	u32 clk_gating_config;
	bool queue_cmd_waits;
	struct workqueue_struct *post_cmd_tx_workq;

	/* panel id of the display */
	u64 panel_id;
	bool is_active;

	bool trusted_vm_env;
	bool hw_ownership;

	int tx_cmd_buf_ndx;
	struct dsi_panel_cmd_set cmd_set;

	struct dsi_display_hfi *dsi_hfi_info;
	struct hfi_prop_listener hfi_cb_obj;

	struct dsi_display_ops display_ops;

	bool enabled;
};

int dsi_display_dev_probe(struct platform_device *pdev);

#if (KERNEL_VERSION(6, 10, 0) <= LINUX_VERSION_CODE)
void dsi_display_dev_remove(struct platform_device *pdev);
#else
int dsi_display_dev_remove(struct platform_device *pdev);
#endif

/**
 * dsi_display_get_num_of_displays() - returns number of display devices
 *				       supported.
 * @dev: Pointer to DRM device
 * Return: number of displays.
 */
int dsi_display_get_num_of_displays(struct drm_device *dev);

/**
 * dsi_display_get_active_displays - returns pointers for active display devices
 * @dev: Pointer to DRM device
 * @display_array: Pointer to display array to be filled
 * @max_display_count: Size of display_array
 * @Returns: Number of display entries filled
 */
int dsi_display_get_active_displays(struct drm_device *dev, void **display_array,
		u32 max_display_count);

/**
 * dsi_display_get_display_by_name()- finds display by name
 * @name:	name of the display.
 *
 * Return: handle to the display or error code.
 */
struct dsi_display *dsi_display_get_display_by_name(const char *name);

/**
 * dsi_display_set_active_state() - sets the state of the display
 * @display:        Handle to display.
 * @is_active:      state
 */
void dsi_display_set_active_state(struct dsi_display *display, bool is_active);

/**
 * dsi_display_drm_bridge_init() - initializes DRM bridge object for DSI
 * @display:            Handle to the display.
 * @encoder:            Pointer to the encoder object which is connected to the
 *			display.
 * @cesta_client:	Pointer to the display cesta client.
 *
 * Return: error code.
 */
int dsi_display_drm_bridge_init(struct dsi_display *display,
		struct drm_encoder *enc, struct sde_cesta_client *cesta_client);

/**
 * dsi_display_drm_bridge_deinit() - destroys DRM bridge for the display
 * @display:        Handle to the display.
 *
 * Return: error code.
 */
int dsi_display_drm_bridge_deinit(struct dsi_display *display);

/**
 * dsi_display_drm_ext_bridge_init() - initializes DRM bridge for ext bridge
 * @display:            Handle to the display.
 * @enc:                Pointer to the encoder object which is connected to the
 *                      display.
 * @connector:          Pointer to the connector object which is connected to
 *                      the display.
 *
 * Return: error code.
 */
int dsi_display_drm_ext_bridge_init(struct dsi_display *display,
		struct drm_encoder *enc, struct drm_connector *connector);

/**
 * dsi_display_get_info() - returns the display properties
 * @connector:        Pointer to drm connector structure
 * @info:             Pointer to the structure where info is stored.
 * @disp:             Handle to the display.
 *
 * Return: error code.
 */
int dsi_display_get_info(struct drm_connector *connector,
		struct msm_display_info *info, void *disp);

/**
 * dsi_display_get_mode_count() - get number of modes supported by the display
 * @display:            Handle to display.
 * @count:              Number of modes supported
 *
 * Return: error code.
 */
int dsi_display_get_mode_count(struct dsi_display *display, u32 *count);

/**
 * dsi_display_get_modes() - get modes supported by display
 * @display:            Handle to display.
 * @modes;              Output param, list of DSI modes. Number of modes matches
 *                      count got from display->panel->num_display_modes;
 *
 * Return: error code.
 */
int dsi_display_get_modes(struct dsi_display *display,
			  struct dsi_display_mode **modes);

/**
 * dsi_display_put_mode() - free up mode created for the display
 * @display:            Handle to display.
 * @mode:               Display mode to be freed up
 *
 * Return: error code.
 */
void dsi_display_put_mode(struct dsi_display *display,
	struct dsi_display_mode *mode);

/**
 * dsi_display_get_default_lms() - retrieve max number of lms used
 *             for dsi display by traversing through all topologies
 * @display:            Handle to display.
 * @num_lm:             Number of LMs used
 *
 * Return: error code.
 */
int dsi_display_get_default_lms(void *dsi_display, u32 *num_lm);

/*
 * dsi_conn_get_lm_from_mode() - retrieves LM count from dsi mode priv info
 * @display:            Handle to display.
 * @mode:               Pointer to DRM mode structure
 *
 * Return: LM count from dsi panel topology
 */
int dsi_conn_get_lm_from_mode(void *dsi_display, const struct drm_display_mode *mode);

/**
 * dsi_display_find_mode() - retrieve cached DSI mode given relevant params
 * @display:            Handle to display.
 * @cmp:                Mode to use as comparison to find original
 * @sub_mode:           Additional mode info to drm display mode
 * @out_mode:           Output parameter, pointer to retrieved mode
 *
 * Return: error code.
 */
int dsi_display_find_mode(struct dsi_display *display,
		struct dsi_display_mode *cmp,
		struct msm_sub_mode *sub_mode,
		struct dsi_display_mode **out_mode);
/**
 * dsi_display_validate_mode() - validates if mode is supported by display
 * @display:             Handle to display.
 * @mode:                Mode to be validated.
 * @flags:               Modifier flags.
 *
 * Return: 0 if supported or error code.
 */
int dsi_display_validate_mode(struct dsi_display *display,
				  struct dsi_display_mode *mode,
				  u32 flags);

/**
 * dsi_display_validate_mode_change() - validates mode if variable refresh case
 *				or dynamic clk change case
 * @display:             Handle to display.
 * @mode:                Mode to be validated..
 *
 * Return: 0 if  error code.
 */
int dsi_display_validate_mode_change(struct dsi_display *display,
			struct dsi_display_mode *cur_dsi_mode,
			struct dsi_display_mode *mode);

/**
 * dsi_display_set_mode() - Set mode on the display.
 * @display:           Handle to display.
 * @mode:              mode to be set.
 * @flags:             Modifier flags.
 *
 * Return: error code.
 */
int dsi_display_set_mode(struct dsi_display *display,
			 struct dsi_display_mode *mode,
			 u32 flags);

/**
 * dsi_display_prepare() - prepare display
 * @display:          Handle to display.
 *
 * Prepare will perform power up sequences for the host and panel hardware.
 * Power and clock resources might be turned on (depending on the panel mode).
 * The video engine is not enabled.
 *
 * Return: error code.
 */
int dsi_display_prepare(struct dsi_display *display);

/**
 * dsi_display_splash_res_cleanup() - cleanup for continuous splash
 * @display:    Pointer to dsi display
 * Returns:     Zero on success
 */
int dsi_display_splash_res_cleanup(struct  dsi_display *display);

/**
 * dsi_display_config_ctrl_for_cont_splash()- Enable engine modes for DSI
 *                                     controller during continuous splash
 * @display: Handle to DSI display
 *
 * Return:        returns error code
 */
int dsi_display_config_ctrl_for_cont_splash(struct dsi_display *display);

/**
 * dsi_display_pinctrl_toggle_te_function() - Toggle TE GPIO to refresh hardware
 *                                            state tracking
 * @display: Handle to DSI display
 *
 * Return: error code
 */
int dsi_display_pinctrl_toggle_te_function(void *display);

/**
 * dsi_display_enable() - enable display
 * @display:            Handle to display.
 *
 * Enable will turn on the host engine and the panel. At the end of the enable
 * function, Host and panel hardware are ready to accept pixel data from
 * upstream.
 *
 * Return: error code.
 */
int dsi_display_enable(struct dsi_display *display);

/**
 * dsi_display_post_enable() - perform post enable operations.
 * @display:         Handle to display.
 *
 * Some panels might require some commands to be sent after pixel data
 * transmission has started. Such commands are sent as part of the post_enable
 * function.
 *
 * Return: error code.
 */
int dsi_display_post_enable(struct dsi_display *display);

/**
 * dsi_display_pre_disable() - perform pre disable operations.
 * @display:          Handle to display.
 *
 * If a panel requires commands to be sent before pixel data transmission is
 * stopped, those can be sent as part of pre_disable.
 *
 * Return: error code.
 */
int dsi_display_pre_disable(struct dsi_display *display);

/**
 * dsi_display_disable() - disable panel and host hardware.
 * @display:             Handle to display.
 *
 * Disable host and panel hardware and pixel data transmission can not continue.
 *
 * Return: error code.
 */
int dsi_display_disable(struct dsi_display *display);

/**
 * dsi_pre_clkoff_cb() - Callback before clock is turned off
 * @priv: private data pointer.
 * @clk_type: clock which is being turned on.
 * @l_type: specifies if the clock is HS or LP type. Valid only for link clocks.
 * @new_state: next state for the clock.
 *
 * @return: error code.
 */
int dsi_pre_clkoff_cb(void *priv, enum dsi_clk_type clk_type,
		enum dsi_lclk_type l_type,
		enum dsi_clk_state new_state);

/**
 * dsi_display_update_pps() - update PPS buffer.
 * @pps_cmd:             PPS buffer.
 * @display:             Handle to display.
 *
 * Copies new PPS buffer into display structure.
 *
 * Return: error code.
 */
int dsi_display_update_pps(char *pps_cmd, void *display);

/**
 * dsi_post_clkoff_cb() - Callback after clock is turned off
 * @priv: private data pointer.
 * @clk_type: clock which is being turned on.
 * @l_type: specifies if the clock is HS or LP type. Valid only for link clocks.
 * @curr_state: current state for the clock.
 *
 * @return: error code.
 */
int dsi_post_clkoff_cb(void *priv, enum dsi_clk_type clk_type,
		enum dsi_lclk_type l_type,
		enum dsi_clk_state curr_state);

/**
 * dsi_post_clkon_cb() - Callback after clock is turned on
 * @priv: private data pointer.
 * @clk_type: clock which is being turned on.
 * @l_type: specifies if the clock is HS or LP type. Valid only for link clocks.
 * @curr_state: current state for the clock.
 *
 * @return: error code.
 */
int dsi_post_clkon_cb(void *priv, enum dsi_clk_type clk_type,
		enum dsi_lclk_type l_type,
		enum dsi_clk_state curr_state);

/**
 * dsi_pre_clkon_cb() - Callback before clock is turned on
 * @priv: private data pointer.
 * @clk_type: clock which is being turned on.
 * @l_type: specifies if the clock is HS or LP type. Valid only for link clocks.
 * @new_state: next state for the clock.
 *
 * @return: error code.
 */
int dsi_pre_clkon_cb(void *priv, enum dsi_clk_type clk_type,
		enum dsi_lclk_type l_type,
		enum dsi_clk_state new_state);

/**
 * dsi_display_unprepare() - power off display hardware.
 * @display:            Handle to display.
 *
 * Host and panel hardware is turned off. Panel will be in reset state at the
 * end of the function.
 *
 * Return: error code.
 */
int dsi_display_unprepare(struct dsi_display *display);

int dsi_display_set_tpg_state(struct dsi_display *display, bool enable,
		enum dsi_test_pattern type,
		u32 init_val,
		enum dsi_ctrl_tpg_pattern pattern);

/**
 * dsi_display_set_lp2_load() - Add or remove LP2 load on DSI display supplies.
 * @display:		Handle to display.
 * @enable:		Boolean to control whether to add or remove
 * the LP2 load.
 *
 * Return: error code.
 */
int dsi_display_set_lp2_load(struct dsi_display *display, bool enable);

int dsi_display_clock_gate(struct dsi_display *display, bool enable);

int dsi_dispaly_static_frame(struct dsi_display *display, bool enable);

/**
 * dsi_display_get_drm_panel() - get drm_panel from display.
 * @display:            Handle to display.
 * Get drm_panel which was inclued in dsi_display's dsi_panel.
 *
 * Return: drm_panel/NULL.
 */
struct drm_panel *dsi_display_get_drm_panel(struct dsi_display *display);

/**
 * dsi_display_has_dsc_switch_support() - check if dsc switch is supported.
 * @display:            Handle to display.
 *
 * Return: True of panel supports both dsc and non-dsc modes.
 */
bool dsi_display_has_dsc_switch_support(struct dsi_display *display);

/**
 * dsi_display_enable_event() - enable interrupt based connector event
 * @connector:          Pointer to drm connector structure
 * @display:            Handle to display.
 * @event_idx:          Event index.
 * @event_info:         Event callback definition.
 * @enable:             Whether to enable/disable the event interrupt.
 */
void dsi_display_enable_event(struct drm_connector *connector,
		struct dsi_display *display,
		uint32_t event_idx, struct dsi_event_cb_info *event_info,
		bool enable);

/**
 * dsi_display_set_backlight() - set backlight
 * @connector:          Pointer to drm connector structure
 * @display:            Handle to display.
 * @bl_lvl:             Backlight level.
 * @event_info:         Event callback definition.
 * @enable:             Whether to enable/disable the event interrupt.
 */
int dsi_display_set_backlight(struct drm_connector *connector,
		void *display, u32 bl_lvl);

/**
 * dsi_display_check_status() - check if panel is dead or alive
 * @connector:          Pointer to drm connector structure
 * @display:            Handle to display.
 * @te_check_override:	Whether check for TE from panel or default check
 */
int dsi_display_check_status(struct drm_connector *connector, void *display,
				bool te_check_override);

/**
 * dsi_display_cmd_transfer() - transfer command to the panel
 * @connector:           Pointer to drm connector structure
 * @display:             Handle to display.
 * @cmd_buf:             Command buffer
 * @cmd_buf_len:         Command buffer length in bytes
 * @do_peripheral_flush: Flag for sending this command with peripheral flush
 */
int dsi_display_cmd_transfer(struct drm_connector *connector,
		void *display, const char *cmd_buffer,
		u32 cmd_buf_len, bool do_peripheral_flush);

/**
 * dsi_display_cmd_receive() - receive response from the panel
 * @display:            Handle to display.
 * @cmd_buf:            Command buffer
 * @cmd_buf_len:        Command buffer length in bytes
 * @recv_buf:           Receive buffer
 * @recv_buf_len:       Receive buffer length in bytes
 * @ts:                 Command time stamp in nano-seconds.
 */
int dsi_display_cmd_receive(void *display, const char *cmd_buf,
				u32 cmd_buf_len, u8 *recv_buf, u32 recv_buf_len, ktime_t *ts);

/**
 * dsi_display_soft_reset() - perform a soft reset on DSI controller
 * @display:         Handle to display
 *
 * The video, command and controller engines will be disabled before the
 * reset is triggered. After, the engines will be re-enabled to the same state
 * as before the reset.
 *
 * If the reset is done while MDP timing engine is turned on, the video
 * engine should be re-enabled only during the vertical blanking time.
 *
 * Return: error code
 */
int dsi_display_soft_reset(void *display);

/**
 * dsi_display_set_power - update power/dpms setting
 * @connector: Pointer to drm connector structure
 * @power_mode: One of the following,
 *              SDE_MODE_DPMS_ON
 *              SDE_MODE_DPMS_LP1
 *              SDE_MODE_DPMS_LP2
 *              SDE_MODE_DPMS_STANDBY
 *              SDE_MODE_DPMS_SUSPEND
 *              SDE_MODE_DPMS_OFF
 * @display: Pointer to private display structure
 * Returns: Zero on success
 */
int dsi_display_set_power(struct drm_connector *connector,
		int power_mode, void *display);

/*
 * dsi_display_dcs_cmd_tx - send arbitrary DCS command to panel
 * @display: Pointer to private display structure
 * @cmd: Enum identifying the command
 * Returns: Zero on success
 */
int dsi_display_dcs_cmd_tx(struct dsi_display *display, enum dsi_cmd_set_type cmd);

/*
 * dsi_display_pre_kickoff - program kickoff-time features
 * @connector: Pointer to drm connector structure
 * @display: Pointer to private display structure
 * @params: Parameters for kickoff-time programming
 * Returns: Zero on success
 */
int dsi_display_pre_kickoff(struct drm_connector *connector,
		struct dsi_display *display,
		struct msm_display_kickoff_params *params);

/*
 * dsi_display_pre_commit - program pre commit features
 * @display: Pointer to private display structure
 * @params: Parameters for pre commit time programming
 * Returns: Zero on success
 */
int dsi_display_pre_commit(void *display,
		struct msm_display_conn_params *params);

/*
 * dsi_display_process_dcs_cmd_bitmask - process a bit mask to send multiple
 *                                       DCS command sets in a batch
 * @display: Pointer to private display structure
 * @params: Parameters for DCS command bit mask and peripheral flush
 * Returns: Zero on success
 */
int dsi_display_process_dcs_cmd_bitmask(void *display,
		struct msm_display_conn_params *params);

/**
 * dsi_display_get_dst_format() - get dst_format from DSI display
 * @connector:        Pointer to drm connector structure
 * @display:         Handle to display
 *
 * Return: enum dsi_pixel_format type
 */
enum dsi_pixel_format dsi_display_get_dst_format(
		struct drm_connector *connector,
		void *display);

/**
 * dsi_display_cont_splash_config() - initialize splash resources
 * @display:         Handle to display
 *
 * Return: Zero on Success
 */
int dsi_display_cont_splash_config(void *display);

/**
 * dsi_display_cont_splash_res_disable() - Disable resource votes added in probe
 * @display:    Pointer to dsi display
 * Returns:     Zero on success
 */
int dsi_display_cont_splash_res_disable(void *display);

/*
 * dsi_display_get_panel_vfp - get panel vsync
 * @display: Pointer to private display structure
 * @h_active: width
 * @v_active: height
 * Returns: v_front_porch on success error code on failure
 */
int dsi_display_get_panel_vfp(void *display,
	int h_active, int v_active);

/**
 * dsi_display_dump_clks_state() - dump clocks state to console
 * @display:         Handle to display
 *
 * Return: Zero on Success
 */
int dsi_display_dump_clks_state(struct dsi_display *display);

/**
 * dsi_display_update_dyn_bit_clk() - update mode timing to compensate for dynamic bit clock
 * @display:         Handle to display
 * @mode:            Mode to be updated
 * Return: Zero on Success
 */
int dsi_display_update_dyn_bit_clk(struct dsi_display *display, struct dsi_display_mode *mode);

/**
 * dsi_display_restore_bit_clk() - restore mode bit clock rate value from dynamic bit clock
 * @display:         Handle to display
 * @mode:            Mode to be updated
 * Return: Zero on Success
 */
int dsi_display_restore_bit_clk(struct dsi_display *display, struct dsi_display_mode *mode);

/**
 * dsi_display_mode_match() - compares two dsi mode structures
 * @mode1:       dsi_display_mode to be compared
 * @mode2:       dsi_display_mode to be compared
 * @match_flags: Values to compare
 * Return: True if mode matches
 */
bool dsi_display_mode_match(const struct dsi_display_mode *mode1,
		struct dsi_display_mode *mode2, unsigned int match_flags);

/**
 * dsi_display_update_transfer_time() - update DSI transfer time and clocks
 * @display:     handle to display
 * @transfer_time: transfer time value to be updated
 *
 * Return: error code
 */
int dsi_display_update_transfer_time(void *display, u32 transfer_time);

/**
 * dsi_display_avoid_cmd_transfer() - Avoid DSI command transfer
 * @display:     handle to display
 * @avoid_transfer: true to avoid transfer, false to allow transfer
 *
 * Return: error code
 */
int dsi_display_avoid_cmd_transfer(void *display, bool avoid_transfer);

/**
 * dsi_display_get_panel_scan_line() - get panel scan line
 * @display:     handle to display
 * @scan_line:   scan line buffer value
 * @scan_line_ts:   scan line time stamp value in nano-seconds
 *
 * Return: error code
 */
int dsi_display_get_panel_scan_line(void *display, u16 *scan_line, ktime_t *scan_line_ts);

/**
 * dsi_display_phy_enable() - enables the phy for the display
 * @display: Handle to display
 * @m_src: Configuration for PLL
 *
 * Return: Zero on Success
 */
int dsi_display_phy_enable(struct dsi_display *display, enum dsi_phy_pll_source m_src);

/**
 * dsi_display_phy_disable() - disables the phy for the display
 * @display: Handle to display
 *
 * Return: Zero on Success
 */
int dsi_display_phy_disable(struct dsi_display *display);

/**
 * dsi_display_phy_sw_reset() - enforces sw reset on the phy
 * @display: Handle to display
 *
 * Return: Zero on Success
 */
int dsi_display_phy_sw_reset(struct dsi_display *display);

/**
 * dsi_display_phy_idle_off() - puts the phy to idle
 * @display: Handle to display
 *
 * Return: Zero on Success
 */
int dsi_display_phy_idle_off(struct dsi_display *display);

/**
 * dsi_display_phy_idle_on() - brings the phy out of idle
 * @display: Handle to display
 * @mmss_clamp: bool to indicate whether clamp should be enabled
 * @m_src: Configuration for PLL
 *
 * Return: Zero on Success
 */
int dsi_display_phy_idle_on(struct dsi_display *display, bool mmss_clamp,
		enum dsi_phy_pll_source m_src);

/**
 * dsi_display_set_clk_src() - set parent of RCG branch clock
 * @display: Handle to display
 * @set_xo: bool to indicate whether to set parent of RCG to xo clock or PLL
 *
 * Return: Zero on Success
 */
int dsi_display_set_clk_src(struct dsi_display *display, bool set_xo);

/**
 * dsi_display_phy_configure() - configure DSI PHY PLL
 * @priv: Handle to display
 * @commit: bool to indicate suspend resume use case
 *
 * Return: Zero on Success
 */
int dsi_display_phy_configure(void *priv, bool commit);

/**
 * dsi_display_phy_pll_toggle() - toggle DSI PHY PLL
 * @priv: Handle to display
 * @enable: bool to enable / disable DSI PHY PLL
 *
 * Return: Zero on Success
 */
int dsi_display_phy_pll_toggle(void *priv, bool enable);

/**
 * is_skip_op_required() - check cont splash or trusted vm environment
 * @display: Handle to display
 *
 * Return: True if continuous splash or trusted vm environment
 */
bool is_skip_op_required(struct dsi_display *display);

/**
 * dsi_display_set_clk_state() - set clk state request from MDP
 * @display:     Handle to display
 * @clk_type:   Clock which is being controlled.
 * @clk_state:  Desired state of clock
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_display_set_clk_state(void *display, u32 clk_type, u32 clk_state);

/**
 * dsi_display_get_clk_rate() - get clk rate
 * @display:    Handle to display
 * @idx:        DSI controller index
 * @clk_type:   Clock which whose rate is being retrieved
 * @clk_state:  Pointer to which clock rate will be written on success
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_display_get_clk_rate(void *display, u32 idx, u32 clk_type, u64 *clk_rate);

/**
 * dsi_display_set_idle_pc_state() - set idle pc state
 * @display:    Handle to display
 * @idle_pc:    Idle power collapse status
 */
void dsi_display_set_idle_pc_state(void *display, bool idle_pc);

/**
 * dsi_display_ctl_init() - setup hfi dependencies
 * @display:	Handle to display
 *
 */
int dsi_display_ctl_init(void *display, void *hfi_priv);

/**
 * dsi_display_ctl_pre_transition() - prepare for hfi transition
 * @display:	Handle to display
 *
 */
int dsi_display_ctl_pre_transition(void *display);

/**
 * dsi_display_ctl_post_transition() - revert after hfi transition
 * @display:	Handle to display
 *
 */
int dsi_display_ctl_post_transition(void *display);

/**
 * dsi_display_get_phandle_count() - get phandle count for DT property
 * @display:    Handle to display
 * @propname:   DT property name
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_display_get_phandle_count(struct dsi_display *display,
			const char *propname);

/**
 * dsi_display_get_phandle_index() - get phandle index for DT property
 * @display:    Handle to display
 * @propname:   DT property name
 * @count:      Count of phandle in DT property
 * @index:      Index of phandle in DT property
 *
 * return: error code in case of failure or 0 for success.
 */
int dsi_display_get_phandle_index(
		struct dsi_display *display,
		const char *propname, int count, int index);

#endif /* _DSI_DISPLAY_H_ */
