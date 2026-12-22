/*
 * Copyright (c) 2013-2016, 2025-2026 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 */

/****************************************************************************
 * @file
 * Wind River CGTS Platform Node "Handlers" Implementation
 *
 * Description: This file contains the handlers that implement the X.731 FSM.

 * Interfaces:
 *
 *  nodeLinkClass::subf_enable_handler
 *  nodeLinkClass::     disable_handler
 *  nodeLinkClass::     delete_handler
 *  nodeLinkClass::degrade_handler
 *  nodeLinkClass::reset_handler
 *  nodeLinkClass::event_handler
 *  nodeLinkClass::recovery_handler

 ****************************************************************************/

using namespace std;

#define __AREA__ "hdl"

#include "nodeClass.h"    /* All base stuff                  */
#include "mtcAlarm.h"     /* for ... mtcAlarm_<severity>     */
#include "mtcNodeMsg.h"   /* for ... send_mtc_cmd            */
#include "nodeTimers.h"   /* for ... mtcTimer_start/stop     */
#include "jsonUtil.h"     /* for ... jsonApi_array_value     */
#include "mtcNodeHdlrs.h" /* for ... mtcTimer_handler        */
#include "mtcInvApi.h"    /* for ... SYSINV API              */
#include "mtcSmgrApi.h"   /* for ... SM API                  */
#include "mtcVimApi.h"    /* for ... VIm API                 */

#include "daemon_common.h"

int nodeLinkClass::enable_subf_handler ( struct nodeLinkClass::node * node_ptr )
{
    int rc = PASS ;

    if ( node_ptr->ar_disabled == true )
    {
        enableStageChange ( node_ptr, MTC_ENABLE__START );
        return (rc);
    }

    /* Setup the log prefix */
    string name = node_ptr->hostname ;
    name.append("-worker");

    switch ( (int)node_ptr->enableStage )
    {
        case MTC_ENABLE__FAILURE_WAIT:
        {
            if ( node_ptr->mtcTimer.ring == true )
            {
                wlog ("%s workQueue empty timeout, purging ...\n", name.c_str());
            }
            else
            {
                /* give the work queues some time to complete */
                rc = workQueue_done ( node_ptr );
                if ( rc == RETRY )
                {
                    /* wait longer */
                    break ;
                }
            }
            workQueue_purge ( node_ptr );
            doneQueue_purge ( node_ptr );

            force_full_enable ( node_ptr ) ;
            break ;
        }

        case MTC_ENABLE__START:
        {
            plog ("%s Subf Enable FSM (from start)\n", name.c_str());

            node_ptr->unknown_health_reported = false ;
            node_ptr->goEnabled_failed_subf   = false ;
            node_ptr->hbsClient_ready         = false ;

            /* load worker subfunciton alarm state */
            EFmAlarmSeverityT sev = mtcAlarm_state ( node_ptr->hostname,
                                                 MTC_ALARM_ID__CH_COMP);
            if ( sev != FM_ALARM_SEVERITY_CLEAR )
            {
                node_ptr->alarms[MTC_ALARM_ID__CH_COMP] = sev ;
                node_ptr->degrade_mask |= DEGRADE_MASK_SUBF;
            }

            /* start a timer that waits for the /var/run/.worker_config_complete flag */
            mtcTimer_reset ( node_ptr->mtcTimer );
            mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, MTC_WORKER_CONFIG_TIMEOUT );

            enableStageChange ( node_ptr, MTC_ENABLE__CONFIG_COMPLETE_WAIT );
            break ;
        }

        /* Wait for the CONFIG_WORKER_COMPUTE flag file that indicates
         * that the worker part of the combo-blade init is finished */
        case MTC_ENABLE__CONFIG_COMPLETE_WAIT:
        {
            /* look for file */
            if ( node_ptr->mtce_flags & MTC_FLAG__SUBF_CONFIGURED )
            {
                mtcTimer_reset (node_ptr->mtcTimer);
                plog ("%s Subf Configured OK (oob:%x)\n",
                          name.c_str(), node_ptr->mtce_flags);
                enableStageChange ( node_ptr, MTC_ENABLE__GOENABLED_TIMER );
                alarm_config_clear ( node_ptr );
                break ;
            }

            if (( node_ptr->mtce_flags ) &&
                (( !node_ptr->mtce_flags & MTC_FLAG__I_AM_CONFIGURED ) ||
                 (  node_ptr->mtce_flags & MTC_FLAG__I_AM_NOT_HEALTHY )))
            {
                mtcTimer_reset (node_ptr->mtcTimer);

                elog ("%s configuration failed or incomplete (oob:%x)\n",
                          name.c_str(), node_ptr->mtce_flags);

                alarm_config_failure ( node_ptr );

                mtcInvApi_update_task ( node_ptr, MTC_TASK_SUBF_CONFIG_FAIL );

                enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );

                /* handle auto recovery for this failure */
                if ( ar_manage ( node_ptr,
                                 MTC_AR_DISABLE_CAUSE__CONFIG,
                                 MTC_TASK_AR_DISABLED_CONFIG ) != PASS )
                    break ;
            }

            /* timeout handling */
            else if ( node_ptr->mtcTimer.ring == true )
            {
                elog ("%s configuration timeout (%d secs) (oob:%x)\n",
                          name.c_str(),
                          MTC_WORKER_CONFIG_TIMEOUT,
                          node_ptr->mtce_flags);

                alarm_config_failure ( node_ptr );

                mtcInvApi_update_task ( node_ptr, MTC_TASK_SUBF_CONFIG_TO );

                enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );

                /* handle auto recovery for this failure */
                if ( ar_manage ( node_ptr,
                                 MTC_AR_DISABLE_CAUSE__CONFIG,
                                 MTC_TASK_AR_DISABLED_CONFIG ) != PASS )
                    break ;
            }
            else
            {
                ; /* wait longer */
            }
            break ;
        }

        case MTC_ENABLE__GOENABLED_TIMER:
        {
            /*****************************************************************
             *
             * issue: subfunction go-enable patching script fails and
             * maintenance reboots the active controller when no-reboot
             * patching maintenance in AIO.
             *
             * The fix is to avoid running the subfunction go-enabled tests
             * on self while patching.
             *
             ****************************************************************/
            if (( THIS_HOST ) &&
                (( daemon_is_file_present ( PATCHING_IN_PROG_FILE )) ||
                 ( daemon_is_file_present ( NODE_IS_PATCHED_FILE ))))
            {
                ilog ("%s skipping out-of-service tests while self patching\n", name.c_str());

                /* set the goenabled complete flag */
                daemon_log ( GOENABLED_SUBF_PASS, "out-of-service tests skipped due to patching");
                node_ptr->goEnabled_failed_subf = false ;

                alarm_compute_clear ( node_ptr, true );

                /* ok. great, got the go-enabled message, lets move on */
                enableStageChange ( node_ptr, MTC_ENABLE__HEARTBEAT_CHECK );
                break ;
            }
            ilog ("%s running out-of-service tests\n", name.c_str());

            /* See if the host is there and already in the go enabled state */
            send_mtc_cmd ( node_ptr->hostname, MTC_REQ_SUBF_GOENABLED, MGMNT_INTERFACE );

            /* start the reboot timer - is cought in the mtc alive case */
            mtcTimer_reset ( node_ptr->mtcTimer );
            mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, this->goenabled_timeout );

            /* start waiting fhr the ENABLE READY message */
            enableStageChange ( node_ptr, MTC_ENABLE__GOENABLED_WAIT );

            node_ptr->goEnabled_subf = false ;
            node_ptr->goEnabled_failed_subf = false ;

            break ;
        }
        case MTC_ENABLE__GOENABLED_WAIT:
        {
            bool goenable_failed_subf = false ;

            /* search for the Go Enable message */
            if (( node_ptr->health == NODE_UNHEALTHY ) ||
                ( node_ptr->mtce_flags & MTC_FLAG__I_AM_NOT_HEALTHY) ||
                ( node_ptr->mtce_flags & MTC_FLAG__SUBF_GOENABLE_FAIL) ||
                ( node_ptr->goEnabled_failed_subf == true ))
            {
                mtcTimer_reset ( node_ptr->mtcTimer );
                elog ("%s one or more out-of-service subfunction tests failed\n", name.c_str());

                mtcInvApi_update_task ( node_ptr, MTC_TASK_SUBF_INTEST_FAIL );
                enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );
                goenable_failed_subf = true ;
            }

            /* search for the Go Enable message */
            else if ( node_ptr->goEnabled_subf == true )
            {
                mtcTimer_reset ( node_ptr->mtcTimer );

                alarm_enabled_clear ( node_ptr, false );
                alarm_compute_clear ( node_ptr, true );

                plog ("%s passed  out-of-service tests\n", name.c_str());

                /* O.K. clearing the state now that we got it */
                // node_ptr->goEnabled_subf        = true ;
                node_ptr->goEnabled_failed_subf = false ;

                /* ok. great, got the go-enabled message, lets move on */

                enableStageChange ( node_ptr, MTC_ENABLE__HEARTBEAT_CHECK );
                break ;
            }

            else if ( node_ptr->mtcTimer.ring == true )
            {
                elog ("%s out-of-service test execution timeout\n", name.c_str());

                mtcInvApi_update_task ( node_ptr, MTC_TASK_SUBF_INTEST_TO );
                enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );
                goenable_failed_subf = true ;
            }
            else
            {
                ; /* wait some more */
            }

            if ( goenable_failed_subf == true )
            {
                alarm_compute_failure ( node_ptr, FM_ALARM_SEVERITY_CRITICAL );

                /* handle auto recovery for this failure */
                if ( ar_manage ( node_ptr,
                                 MTC_AR_DISABLE_CAUSE__GOENABLE,
                                 MTC_TASK_AR_DISABLED_GOENABLE ) != PASS )
                    break ;
            }
            break ;
        }
        case MTC_ENABLE__HEARTBEAT_CHECK:
        {
            if ( THIS_HOST )
            {
                enableStageChange ( node_ptr, MTC_ENABLE__STATE_CHANGE );
            }
            else
            {
                /* allow the fsm to wait for up to 1 minute for the
                 * hbsClient's ready event before starting heartberat
                 * test. */
                mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, MTC_MINS_1 );
                enableStageChange ( node_ptr, MTC_ENABLE__HEARTBEAT_WAIT );
            }

            break ;
        }
        case MTC_ENABLE__HEARTBEAT_WAIT:
        {
            if ( mtcTimer_expired ( node_ptr->mtcTimer ) )
            {
                wlog ("%s hbsClient ready event timeout\n", name.c_str());
            }
            else if ( node_ptr->hbsClient_ready == false )
            {
                 break ;
            }
            else
            {
                mtcTimer_reset ( node_ptr->mtcTimer );
            }


            if ( this->hbs_failure_action == HBS_FAILURE_ACTION__NONE )
            {
                enableStageChange ( node_ptr, MTC_ENABLE__STATE_CHANGE );
            }
            else
            {
                plog ("%s Starting %d sec Heartbeat Soak (with%s)\n",
                      name.c_str(),
                      MTC_HEARTBEAT_SOAK_BEFORE_ENABLE,
                      node_ptr->hbsClient_ready ? " ready event" : "out ready event"  );

                /* allow heartbeat to run for 10 seconds before we declare enable */
                mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, MTC_HEARTBEAT_SOAK_BEFORE_ENABLE );
                enableStageChange ( node_ptr, MTC_ENABLE__HEARTBEAT_SOAK );

                /* Start Monitoring heartbeat */
                send_hbs_command ( node_ptr->hostname, MTC_CMD_START_HOST );
            }
            break ;
        }
        case MTC_ENABLE__HEARTBEAT_SOAK:
        {
            if ( node_ptr->mtcTimer.ring == true )
            {
                plog ("%s heartbeating\n", name.c_str() );

                /* handle auto recovery ear for thsi potential cause */
                node_ptr->ar_cause = MTC_AR_DISABLE_CAUSE__NONE ;
                node_ptr->ar_count[MTC_AR_DISABLE_CAUSE__HEARTBEAT] = 0 ;

                /* if heartbeat is not working then we will
                 * never get here and enable the host */
                enableStageChange ( node_ptr, MTC_ENABLE__STATE_CHANGE );
            }
            break ;
        }
        case MTC_ENABLE__STATE_CHANGE:
        {
            /* Check the work queue complete and done status's */
            mtcInvApi_force_task ( node_ptr, "" );

            /* Now that we have posted the unlocked-enabled-available state we need
             * to force the final part of the enable sequence through */
            if ( node_ptr->adminAction == MTC_ADMIN_ACTION__NONE )
            {
                adminActionChange ( node_ptr, MTC_ADMIN_ACTION__ENABLE );
            }
            enableStageChange ( node_ptr, MTC_ENABLE__WORKQUEUE_WAIT );

            /* Start a timer that failed enable if the work queue
             * does not empty or if commands in the done queue have failed */
            mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, work_queue_timeout );

            break ;
        }
        case MTC_ENABLE__WORKQUEUE_WAIT:
        {
            bool fail = false ;
            rc = workQueue_done ( node_ptr );
            if ( rc == RETRY )
            {
                /* wait longer */
                break ;
            }
            else if ( rc == FAIL_WORKQ_TIMEOUT )
            {
                elog ("%s enable failed ; Enable workQueue timeout, purging ...\n", name.c_str());

                mtcInvApi_update_task ( node_ptr, MTC_TASK_ENABLE_WORK_TO );

                fail = true ;
            }
            else if ( rc != PASS )
            {
                elog ("%s enable failed ; Enable doneQueue has failed commands\n", name.c_str());

                mtcInvApi_update_task ( node_ptr, MTC_TASK_ENABLE_WORK_FAIL );

                fail = true ;
            }
            else if ( this->system_type != SYSTEM_TYPE__AIO__SIMPLEX )
            {
                /* Loop over the heartbeat interfaces and fail the Enable if any of them are failing */
                for ( int i = 0 ; i < MAX_IFACES ; i++ )
                {
                    if ( node_ptr->heartbeat_failed[i] == true )
                    {
                        elog ("%s Enable failure due to %s Network *** Heartbeat Loss ***\n",
                                  name.c_str(),
                                  get_iface_name_str ((iface_enum)i));

                        mtcInvApi_update_task ( node_ptr, MTC_TASK_ENABLE_FAIL_HB );
                        fail = true ;
                    }
                }
            }
            if ( fail == true )
            {
                enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );
                break ;
            }
            else
            {
                if (( node_ptr->alarms[MTC_ALARM_ID__CH_COMP] != FM_ALARM_SEVERITY_CLEAR ) ||
                    ( node_ptr->alarms[MTC_ALARM_ID__ENABLE] != FM_ALARM_SEVERITY_CLEAR ) ||
                    ( node_ptr->alarms[MTC_ALARM_ID__CONFIG] != FM_ALARM_SEVERITY_CLEAR ))
                {
                    wlog ("%s enable to degraded migration due to alarm [%d:%d:%d]\n",
                              name.c_str(),
                              node_ptr->alarms[MTC_ALARM_ID__CH_COMP],
                              node_ptr->alarms[MTC_ALARM_ID__ENABLE],
                              node_ptr->alarms[MTC_ALARM_ID__CONFIG] );

                    enableStageChange ( node_ptr, MTC_ENABLE__SUBF_FAILED );
                }
                else if ( node_ptr->degrade_mask )
                {
                    enableStageChange ( node_ptr, MTC_ENABLE__DEGRADED );
                }
                else
                {
                    enableStageChange ( node_ptr, MTC_ENABLE__ENABLED );
                }
            }
            break ;
        }
        case MTC_ENABLE__ENABLED:
        {
            bool force = true ;

            /* Set node as unlocked-enabled */
            allStateChange ( node_ptr, MTC_ADMIN_STATE__UNLOCKED,
                                       MTC_OPER_STATE__ENABLED,
                                       MTC_AVAIL_STATUS__AVAILABLE );

            subfStateChange ( node_ptr, MTC_OPER_STATE__ENABLED,
                                        MTC_AVAIL_STATUS__AVAILABLE );

            node_ptr->subf_enabled = true ;
            node_ptr->inservice_failed_subf    = false ;
            if ( this->dor_mode_active )
            {
                report_dor_recovery (  node_ptr , "is ENABLED", "subf" );
            }
            else
            {
                plog ("%s is ENABLED", name.c_str());
                plog ("%s is ENABLED%s", node_ptr->hostname.c_str(), node_ptr->unlocking ? " ; from unlock" : "");
            }

            alarm_compute_clear ( node_ptr, force );

            enableStageChange ( node_ptr, MTC_ENABLE__DONE );

            break ;
        }
        /* Allow the host to come up in the degraded state */
        case MTC_ENABLE__DEGRADED:
        {
            if ( node_ptr->alarms[MTC_ALARM_ID__CH_COMP] == FM_ALARM_SEVERITY_CLEAR )
            {
                subfStateChange ( node_ptr, MTC_OPER_STATE__ENABLED,
                                            MTC_AVAIL_STATUS__AVAILABLE );
            }
            else
            {
                subfStateChange ( node_ptr, MTC_OPER_STATE__DISABLED,
                                            MTC_AVAIL_STATUS__FAILED );
            }

            /* Set node as unlocked-enabled */
            allStateChange ( node_ptr, MTC_ADMIN_STATE__UNLOCKED,
                                       MTC_OPER_STATE__ENABLED,
                                       MTC_AVAIL_STATUS__DEGRADED );

            if ( this->dor_mode_active )
            {
                report_dor_recovery (  node_ptr , "is DEGRADED", "subf" );
            }
            else
            {
                plog ("%s is ENABLED-degraded\n", name.c_str());
            }
            enableStageChange ( node_ptr, MTC_ENABLE__DONE );

            break ;
        }
        /* Allow the host to come up in the degraded state */
        case MTC_ENABLE__SUBF_FAILED:
        {
            subfStateChange ( node_ptr, MTC_OPER_STATE__DISABLED,
                                        MTC_AVAIL_STATUS__FAILED );

            /* Set node as unlocked-enabled */
            allStateChange ( node_ptr, MTC_ADMIN_STATE__UNLOCKED,
                                       MTC_OPER_STATE__ENABLED,
                                       MTC_AVAIL_STATUS__DEGRADED );


            alarm_compute_failure ( node_ptr , FM_ALARM_SEVERITY_CRITICAL ) ;

            /* Start a timer that failed enable if the work queue
             * does not empty or if commands in the done queue have failed */
            mtcTimer_reset ( node_ptr->mtcTimer );
            mtcTimer_start ( node_ptr->mtcTimer, mtcTimer_handler, work_queue_timeout );
            enableStageChange ( node_ptr, MTC_ENABLE__FAILURE_WAIT );

            if ( node_ptr->add_completed == false )
            {
                plog ("%s Host Add Completed (uptime:%d)\n", node_ptr->hostname.c_str(), node_ptr->uptime );
                node_ptr->add_completed = true ;
            }

            break ;
        }
        case MTC_ENABLE__DONE:
        {
            mtcTimer_reset ( node_ptr->mtcTimer );

            if ( is_sm_pair_controller ( node_ptr ) )
            {
                /* Override cmd of ENABLED if action is UNLOCK */
                mtc_cmd_enum cmd = CONTROLLER_ENABLED ;
                if ( node_ptr->adminAction == MTC_ADMIN_ACTION__UNLOCK )
                {
                    cmd = CONTROLLER_UNLOCKED ;
                }
                mtcSmgrApi_request ( node_ptr, cmd );
            }
            mtcVimApi_state_change ( node_ptr, VIM_HOST_ENABLED );

            adminActionChange ( node_ptr, MTC_ADMIN_ACTION__NONE );
            enableStageChange ( node_ptr, MTC_ENABLE__START );

            node_ptr->enabled_count++ ;
            node_ptr->health_threshold_counter = 0 ;

            ar_enable ( node_ptr );
            mtcInvApi_force_task ( node_ptr, "" );

            if ( node_ptr->hostname == this->my_hostname )
            {
                if ( daemon_is_file_present ( NODE_UNLOCK_SECS_FILE ) )
                {
                    unsigned int self_unlock_secs = daemon_get_file_uint ( NODE_UNLOCK_SECS_FILE );
                    if ( self_unlock_secs )
                    {
                        kpi_log ( node_ptr->hostname, KPI_AREA__ACTION,
                                                      KPI_ACTION__UNLOCK,
                                                      KPI_STR__START,
                                                      KPI_STR__COMPLETE,
                                                      self_unlock_secs);
                    }
                    daemon_remove_file(NODE_UNLOCK_SECS_FILE);
                }
            }
            else if ( node_ptr->unlocking == true )
            {
                kpi_log ( node_ptr->hostname, KPI_AREA__ACTION,
                                              KPI_ACTION__UNLOCK,
                                              KPI_STR__START,
                                              KPI_STR__COMPLETE,
                                              node_ptr->start_unlock_time);
                node_ptr->unlocking = false ;
            }
            if ( node_ptr->add_completed == false )
            {
                plog ("%s Host Add Completed (uptime:%d)\n", node_ptr->hostname.c_str(), node_ptr->uptime );
                node_ptr->add_completed = true ;
            }
            break ;
        }
        default:
            rc = FAIL_BAD_CASE ;
    }
    return (rc);
}
